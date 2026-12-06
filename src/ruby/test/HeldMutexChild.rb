# Run by HeldMutexTestCase in a process of its own. A ThreadedSocketAcceptor serves a SynchronizedApplication, and
# its fromApp parks on the "quickfix callbacks" thread while the connection thread that called it holds the
# wrapper's mutex. A transport's constructor, whose sessions call onCreate through the wrapper, and the wrapper's own
# methods wait for that mutex. They held the GVL while they waited, and the parked callback needed it to return: the
# process hung (#239). Each mode prints key=value lines, and a hang is killed by the parent.
require 'quickfix_ruby'
require 'socket'
$stdout.sync = true

dir, mode = ARGV

class MyError < StandardError; end

class App < Quickfix::Application
	attr_accessor :park
	attr_reader :calls

	def initialize(parked)
		super()
		@parked = parked
		@park = false
		@calls = Hash.new(0)
	end

	def onCreate(sessionID); @calls[:onCreate] += 1; end
	def onLogon(sessionID); @calls[:onLogon] += 1; end
	def onLogout(sessionID); @calls[:onLogout] += 1; end
	def toAdmin(message, sessionID); @calls[:toAdmin] += 1; end
	def fromAdmin(message, sessionID); @calls[:fromAdmin] += 1; end
	def toApp(message, sessionID); @calls[:toApp] += 1; end

	# Parks once when asked, on the "quickfix callbacks" thread, while the connection thread that called it holds the
	# SynchronizedApplication's mutex. The sleep lets the main thread run, and make its call, meanwhile.
	def fromApp(message, sessionID)
		@calls[:fromApp] += 1
		return unless @park
		@park = false
		@parked.push(true)
		sleep 2
	end
end

# A log written in Ruby: a constructor reaches the factory's create and the log's onEvent ("Created session").
class EventLog < Quickfix::Log
	def initialize(events); super(); @events = events; end
	def clear; end
	def backup; end
	def onIncoming(s); end
	def onOutgoing(s); end
	def onEvent(s); @events << s; end
end

class EventLogFactory < Quickfix::LogFactory
	attr_reader :events
	def initialize; super; @events = []; end
	def create(*args); EventLog.new(@events); end
	def destroy(log); end
end

TRANSPORTS = %w[SocketAcceptor SocketInitiator SSLSocketAcceptor SSLSocketInitiator ThreadedSocketAcceptor
                ThreadedSocketInitiator ThreadedSSLSocketAcceptor ThreadedSSLSocketInitiator].freeze
CERTS = File.expand_path('../../../bin/cfg/certs', __dir__)

def free_port
	TCPServer.open('127.0.0.1', 0) { |s| s.addr[1] }
end

def settings(dir, name, body)
	File.write("#{dir}/#{name}.cfg", "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\n" + body)
	Quickfix::SessionSettings.new("#{dir}/#{name}.cfg")
end

def acceptor_body(port, sender, target)
	"ConnectionType=acceptor\nSocketAcceptPort=#{port}\n[SESSION]\nBeginString=FIX.4.2\n" \
		"SenderCompID=#{sender}\nTargetCompID=#{target}\n"
end

# A heartbeat no test lasts long enough to see, so that only the calls made here reach toAdmin and fromAdmin.
def initiator_body(port, sender, target)
	"ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\nReconnectInterval=1\n" \
		"HeartBtInt=600\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\nTargetCompID=#{target}\n"
end

# A transport of the named class, made with application and a session of its own, never started. Acceptors get a
# log factory written in Ruby and initiators none, so both constructor overloads run, each on four classes.
def construct(name, application, dir, logs)
	tag = name.upcase
	if name.end_with?('Acceptor')
		tls = name.include?('SSL') ?
			"ServerCertificateFile=#{CERTS}/127_0_0_1_server.crt\nServerCertificateKeyFile=#{CERTS}/127_0_0_1_server.key\n" : ''
		Quickfix.const_get(name).new(application, Quickfix::MemoryStoreFactory.new,
		                             settings(dir, name, tls + acceptor_body(free_port, "A#{tag}", "P#{tag}")), logs)
	else
		tls = name.include?('SSL') ?
			"CertificationAuthoritiesFile=#{CERTS}/certs/cacert.pem\nClientCertificateFile=#{CERTS}/127_0_0_1_client.crt\n" \
			"ClientCertificateKeyFile=#{CERTS}/127_0_0_1_client.key\n" : ''
		Quickfix.const_get(name).new(application, Quickfix::MemoryStoreFactory.new,
		                             settings(dir, name, tls + initiator_body(free_port, "I#{tag}", "P#{tag}")))
	end
end

quiet = Quickfix::ScreenLogFactory.new(false, false, false)
parked = Queue.new
app = App.new(parked)
sync = Quickfix::SynchronizedApplication.new(app)

case mode
when 'constructors', 'methods'
	port = free_port
	acceptor = Quickfix::ThreadedSocketAcceptor.new(sync, Quickfix::MemoryStoreFactory.new,
	                                                settings(dir, 'a', acceptor_body(port, 'ACC', 'INI')), quiet)
	initiator = Quickfix::ThreadedSocketInitiator.new(App.new(Queue.new), Quickfix::MemoryStoreFactory.new,
	                                                  settings(dir, 'i', initiator_body(port, 'INI', 'ACC')), quiet)
	acceptor.start
	initiator.start
	deadline = Time.now + 20
	sleep 0.05 until acceptor.isLoggedOn || Time.now > deadline
	puts "logged_on=#{acceptor.isLoggedOn}"
	toAcceptor = Quickfix::SessionID.new('FIX.4.2', 'INI', 'ACC')
	# The initiator sends an application message; the acceptor's fromApp parks on it. Returns once it has.
	park = lambda do
		app.park = true
		message = Quickfix::Message.new
		message.getHeader.setField(Quickfix::StringField.new(35, 'D'))
		Quickfix::Session.sendToTarget(message, toAcceptor)
		parked.pop
	end
	if mode == 'constructors'
		TRANSPORTS.each do |name|
			logs = name.end_with?('Acceptor') ? EventLogFactory.new : nil
			park.call
			before = app.calls[:onCreate]
			transport = construct(name, sync, dir, logs)
			puts "#{name}.constructed=true"
			puts "#{name}.oncreate=#{app.calls[:onCreate] - before}"
			puts "#{name}.logged=#{logs.events.include?('Created session')}" if logs
			transport.close
		end
	else
		sessionID = Quickfix::SessionID.new('FIX.4.2', 'X', 'Y')
		message = Quickfix::Message.new
		%w[onCreate onLogon onLogout toAdmin toApp fromAdmin fromApp].each do |name|
			park.call
			before = app.calls[name.to_sym]
			sync.public_send(name, *(name.start_with?('on') ? [sessionID] : [message, sessionID]))
			puts "#{name}.returned=true"
			puts "#{name}.calls=#{app.calls[name.to_sym] - before}"
		end
	end
	initiator.stop
	acceptor.stop

when 'skips'
	# rb_thread_call_without_gvl2 skips a call when an interrupt is already pending (#228); Quickfix._forceNextGvlSkip
	# makes it skip. A constructor skipped is tried again, and runs once: one onCreate, its session registered. One
	# skipped with a raise pending delivers the raise and never runs, so it leaves no session registered, and the same
	# settings make a transport afterwards. A SynchronizedApplication method behaves the same.
	sessionID = Quickfix::SessionID.new('FIX.4.2', 'SKIP', 'PEER')
	skipped = settings(dir, 'skip', acceptor_body(free_port, 'SKIP', 'PEER'))
	make = -> { Quickfix::SocketAcceptor.new(sync, Quickfix::MemoryStoreFactory.new, skipped, quiet) }

	before = app.calls[:onCreate]
	Quickfix._forceNextGvlSkip
	acceptor = make.call
	puts "constructed=true"
	puts "oncreate=#{app.calls[:onCreate] - before}"
	puts "registered=#{!Quickfix::Session.lookupSession(sessionID).nil?}"
	acceptor.close

	before = app.calls[:onCreate]
	raised = nil
	begin
		Thread.handle_interrupt(MyError => :on_blocking) do
			Thread.current.raise(MyError)
			Quickfix._forceNextGvlSkip
			make.call
		end
	rescue MyError => error
		raised = error.class.name
	end
	puts "constructor_raised=#{raised}"
	puts "raised_oncreate=#{app.calls[:onCreate] - before}"
	puts "raised_registered=#{!Quickfix::Session.lookupSession(sessionID).nil?}"
	make.call.close
	puts 'made_again=true'

	before = app.calls[:onLogon]
	Quickfix._forceNextGvlSkip
	sync.onLogon(sessionID)
	puts "method_calls=#{app.calls[:onLogon] - before}"

	before = app.calls[:onLogon]
	raised = nil
	begin
		Thread.handle_interrupt(MyError => :on_blocking) do
			Thread.current.raise(MyError)
			Quickfix._forceNextGvlSkip
			sync.onLogon(sessionID)
		end
	rescue MyError => error
		raised = error.class.name
	end
	puts "method_raised=#{raised}"
	puts "raised_method_calls=#{app.calls[:onLogon] - before}"
end
puts 'end=true'
