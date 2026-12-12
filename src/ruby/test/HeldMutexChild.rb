# Run by HeldMutexTestCase in a process of its own. A ThreadedSocketAcceptor serves a SynchronizedApplication, and
# its fromApp parks on a "quickfix callbacks" thread while the connection thread that called it holds the
# wrapper's mutex. A transport's constructor, whose sessions call onCreate through the wrapper, and the wrapper's own
# methods wait for that mutex. They held the GVL while they waited, and the parked callback needed it to return: the
# process hung (#239). So did close() of a logged-on reactor acceptor made with the wrapper, whose destructor calls
# onLogout through it (#267). Without the GVL, that delete can meet an interrupt from another thread, and still
# ends the views it made (delete-interrupted). Each mode prints key=value lines, and a hang is killed by the parent.
require 'quickfix_ruby'
require 'socket'
$stdout.sync = true

dir, mode = ARGV

class MyError < StandardError; end

class App < Quickfix::Application
	attr_accessor :park, :on_logout
	attr_reader :calls, :parking

	def initialize(parked)
		super()
		@parked = parked
		@park = false
		@calls = Hash.new(0)
	end

	def onCreate(sessionID); @calls[:onCreate] += 1; end
	def onLogon(sessionID); @calls[:onLogon] += 1; end

	def onLogout(sessionID)
		@calls[:onLogout] += 1
		@on_logout&.call(sessionID)
	end

	def toAdmin(message, sessionID); @calls[:toAdmin] += 1; end
	def fromAdmin(message, sessionID); @calls[:fromAdmin] += 1; end
	def toApp(message, sessionID); @calls[:toApp] += 1; end

	# Parks once when asked, on a "quickfix callbacks" thread, while the connection thread that called it holds the
	# SynchronizedApplication's mutex. The sleep lets the main thread run, and make its call, meanwhile.
	def fromApp(message, sessionID)
		@calls[:fromApp] += 1
		return unless @park
		@park = false
		@parking = true
		@parked.push(true)
		sleep 2
		@parking = false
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
	attr_reader :events, :created, :destroyed
	def initialize; super; @events = []; @created = 0; @destroyed = 0; end
	def create(*args); @created += 1; EventLog.new(@events); end
	def destroy(log); @destroyed += 1; end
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

# A Logon from PEER to sender, as raw FIX: the peer of a reactor acceptor the script polls.
def raw_logon(sender, target)
	message = Quickfix::Message.new
	header = message.getHeader
	header.setField(Quickfix::StringField.new(8, 'FIX.4.2'))
	header.setField(Quickfix::StringField.new(35, 'A'))
	header.setField(Quickfix::StringField.new(49, sender))
	header.setField(Quickfix::StringField.new(56, target))
	header.setField(Quickfix::IntField.new(34, 1))
	header.setField(Quickfix::StringField.new(52, Time.now.utc.strftime('%Y%m%d-%H:%M:%S')))
	message.setField(Quickfix::IntField.new(98, 0))
	message.setField(Quickfix::IntField.new(108, 600))
	message.toString
end

# A SocketAcceptor made with application, never started but polled until a raw peer has logged on: its destructor
# disconnects that session, which calls onLogout. Returns it, logged on, and the peer's socket.
def logged_on_reactor(application, dir, sender, logs)
	port = free_port
	reactor = Quickfix::SocketAcceptor.new(application, Quickfix::MemoryStoreFactory.new,
	                                       settings(dir, sender, acceptor_body(port, sender, 'PEER')), logs)
	reactor.poll
	peer = TCPSocket.new('127.0.0.1', port)
	peer.write(raw_logon('PEER', sender))
	deadline = Time.now + 15
	reactor.poll until reactor.isLoggedOn || Time.now > deadline
	[reactor, peer]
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
when 'constructors', 'methods', 'close'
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
	if mode == 'close'
		# close() deletes the reactor while the callback holds the wrapper's mutex, which the destructor's onLogout
		# waits for (#267). A thread collects garbage throughout, and the reactor's log factory is written in Ruby: the
		# delete lets other threads run, and its callbacks take the GVL back.
		logs = EventLogFactory.new
		reactor, peer = logged_on_reactor(sync, dir, 'RACC', logs)
		puts "reactor_logged_on=#{reactor.isLoggedOn}"
		park.call
		puts "parking_at_close=#{app.parking}"
		collecting = true
		collector = Thread.new { GC.start(full_mark: true, immediate_sweep: true) while collecting }
		before = app.calls[:onLogout]
		reactor.close
		collecting = false
		collector.join
		puts 'closed=true'
		puts "onlogout=#{app.calls[:onLogout] - before}"
		puts "method_after_close=#{(reactor.isStopped; 'ok') rescue $!.class.name}"
		peer.close

		# The at_exit hook deletes through the same _closeTransport. Its order over transports is ObjectSpace's, and the
		# threaded pair closed first would wait out the park, so the pair is marked closed for this pass, which leaves it
		# the second reactor alone, and unmarked again for the hook at exit.
		reactor, peer = logged_on_reactor(sync, dir, 'HACC', logs)
		puts "hook_reactor_logged_on=#{reactor.isLoggedOn}"
		park.call
		puts "parking_at_hook=#{app.parking}"
		before = app.calls[:onLogout]
		[acceptor, initiator].each { |transport| transport.instance_variable_set(:@quickfixClosed, true) }
		Quickfix._closeAtExit
		[acceptor, initiator].each { |transport| transport.remove_instance_variable(:@quickfixClosed) }
		puts "hook_closed=#{reactor.instance_variable_get(:@quickfixClosed) == true}"
		puts "hook_onlogout=#{app.calls[:onLogout] - before}"
		puts "logs_created=#{logs.created}"
		puts "logs_destroyed=#{logs.destroyed}"
		peer.close
	elsif mode == 'constructors'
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

when 'delete-skips'
	# A transport's delete runs without the GVL (#267), so withoutGvl can skip it (#228). Quickfix._destroyAcceptor is
	# what close() and the at_exit hook delete through, called here directly so that the skip forced lands on the
	# delete and nothing before it. A skipped delete gives the object its pointer back and is tried again: it runs
	# once. One skipped with a raise pending delivers the raise and never runs, and leaves the transport as it was.
	reactor, peer = logged_on_reactor(sync, dir, 'SKIPPED', quiet)
	puts "reactor_logged_on=#{reactor.isLoggedOn}"
	before = app.calls[:onLogout]
	Quickfix._forceNextGvlSkip
	puts "destroyed=#{Quickfix._destroyAcceptor(reactor)}"
	puts "destroyed_onlogout=#{app.calls[:onLogout] - before}"
	puts "method_after_destroy=#{(reactor.isStopped; 'ok') rescue $!.class.name}"
	reactor.instance_variable_set(:@quickfixClosed, true) # deleted, as close() marks it, so the at_exit hook leaves it
	peer.close

	reactor, peer = logged_on_reactor(sync, dir, 'RAISED', quiet)
	puts "raised_reactor_logged_on=#{reactor.isLoggedOn}"
	before = app.calls[:onLogout]
	raised = nil
	begin
		Quickfix._forceNextGvlSkip { raise MyError }
		Quickfix._destroyAcceptor(reactor)
	rescue MyError => error
		raised = error.class.name
	end
	puts "delete_raised=#{raised}"
	puts "raised_onlogout=#{app.calls[:onLogout] - before}"
	puts "kept_logged_on=#{(reactor.isLoggedOn) rescue $!.class.name}"
	puts "kept_registered=#{!Quickfix::Session.lookupSession(Quickfix::SessionID.new('FIX.4.2', 'RAISED', 'PEER')).nil?}"
	reactor.close
	puts "closed_onlogout=#{app.calls[:onLogout] - before}"
	peer.close
when 'delete-interrupted'
	# Since the delete runs without the GVL (#267), another thread's Thread#raise or Thread#kill can arrive while it
	# runs, and Ruby delivers it as the delete returns. onLogout, which the delete calls, keeps a view of its session
	# and wakes the interrupter, which can run only once onLogout has returned and the GVL is free: during the rest of
	# the delete. The view is ended all the same (#197), the session's owner let go, and a second close() returns.
	# The view is called only if ended: one left alive points at the freed session.
	%w[raise kill].each do |how|
		woke = Queue.new
		view = nil
		address = nil
		app.on_logout = lambda do |sessionID|
			view = Quickfix::Session.lookupSession(sessionID)
			address = Quickfix._viewAddress(view)
			woke.push(true)
		end
		reactor, peer = logged_on_reactor(sync, dir, "INTERRUPTED#{how.upcase}", quiet)
		puts "#{how}_reactor_logged_on=#{reactor.isLoggedOn}"
		closer = Thread.new do
			reactor.close
			:closed
		rescue MyError
			:raised
		end
		# Once the closer is off the GVL again ("sleep"): a thread switch before onLogout had returned would land the
		# interrupt in the callback instead.
		interrupter = Thread.new do
			woke.pop
			Thread.pass until closer.status == 'sleep' || !closer.alive?
			how == 'kill' ? closer.kill : closer.raise(MyError)
		end
		interrupter.join
		closer.join
		app.on_logout = nil
		puts "#{how}_closer=#{closer.value.inspect}"
		puts "#{how}_view_made=#{!address.nil?}"
		ended = Quickfix._viewAddress(view).nil?
		puts "#{how}_view_ended=#{ended}"
		puts "#{how}_owner_cleared=#{!Quickfix::TransportViews::OWNERS[address].equal?(reactor)}"
		puts "#{how}_not_dying=#{Quickfix._dyingAt(address).zero?}"
		puts "#{how}_view_call=#{ended ? ((view.getExpectedSenderNum; 'ok') rescue $!.class.name) : 'not-called'}"
		puts "#{how}_second_close=#{(reactor.close.inspect) rescue $!.class.name}"
		peer.close
	end
end
puts 'end=true'
