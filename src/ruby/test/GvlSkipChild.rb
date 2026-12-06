# Run by GvlSkipTestCase in a process of its own. A Session, Initiator or Acceptor method releases the GVL
# through rb_thread_call_without_gvl2, which skips the call when an interrupt is already pending on the
# thread. A skipped call used to run with the GVL held, and one that then waited for a lock a callback held
# -- the callback waiting on a "quickfix callbacks" thread for the GVL -- never returned (#228).
# Quickfix._forceNextGvlSkip forces the skip, which no test can arrange by itself; each mode prints
# key=value lines, and a hang is killed by the parent.
require 'quickfix_ruby'
require 'socket'
$stdout.sync = true

dir, mode = ARGV

class MyError < StandardError; end

class App < Quickfix::Application
	attr_accessor :on_logon
	attr_reader :toapp, :fromapp, :logouts

	def initialize
		super
		@toapp = 0
		@fromapp = 0
		@logouts = 0
	end

	def onCreate(sessionID); end
	def onLogon(sessionID); @on_logon&.call(sessionID); end
	def onLogout(sessionID); @logouts += 1; end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID); end
	def toApp(message, sessionID); @toapp += 1; end
	def fromApp(message, sessionID); @fromapp += 1; end
end

def app_message
	msg = Quickfix::Message.new
	msg.getHeader.setField(Quickfix::StringField.new(35, 'D')) # MsgType=D, an app message -> toApp
	msg
end

# A valid FIX.4.2 Logon on the wire, for a raw-socket peer of a poll()-driven acceptor.
def raw_logon(sender, target, seq)
	msg = Quickfix::Message.new
	header = msg.getHeader
	header.setField(Quickfix::StringField.new(8, 'FIX.4.2'))
	header.setField(Quickfix::StringField.new(35, 'A'))
	header.setField(Quickfix::StringField.new(49, sender))
	header.setField(Quickfix::StringField.new(56, target))
	header.setField(Quickfix::IntField.new(34, seq))
	header.setField(Quickfix::StringField.new(52, Time.now.utc.strftime('%Y%m%d-%H:%M:%S')))
	msg.setField(Quickfix::IntField.new(98, 0))
	msg.setField(Quickfix::IntField.new(108, 30))
	msg.toString
end

def free_port
	TCPServer.open('127.0.0.1', 0) { |s| s.addr[1] }
end

def settings(dir, name, body)
	File.write("#{dir}/#{name}.cfg", "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\n" + body)
	Quickfix::SessionSettings.new("#{dir}/#{name}.cfg")
end

def acceptor_body(port, sender = 'ACC', target = 'INI')
	"ConnectionType=acceptor\nSocketAcceptPort=#{port}\n[SESSION]\nBeginString=FIX.4.2\n" \
		"SenderCompID=#{sender}\nTargetCompID=#{target}\n"
end

def initiator_body(port)
	"ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\nReconnectInterval=1\n" \
		"HeartBtInt=30\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=INI\nTargetCompID=ACC\n"
end

def wait_until(seconds)
	deadline = Time.now + seconds
	sleep 0.05 until yield || Time.now > deadline
	yield
end

quiet = Quickfix::ScreenLogFactory.new(false, false, false)
store = -> { Quickfix::MemoryStoreFactory.new }
sid = Quickfix::SessionID.new('FIX.4.2', 'ACC', 'INI')
first = true
parked = Queue.new
acceptorApp = App.new
initiatorApp = App.new
port = free_port
# The acceptor's first onLogon parks for 3 s on its callbacks thread, where the connection thread that called it
# holds the SynchronizedApplication's mutex until it returns.
acceptorApp.on_logon = lambda do |sessionID|
	next unless first && sessionID.getSenderCompID.getValue == 'ACC'
	first = false
	parked.push(true)
	sleep 3
end

case mode
when 'send_to_target', 'disconnect'
	# The #228 cycle: a skipped call run with the GVL held waits for the SynchronizedApplication's mutex, which a
	# connection thread holds while its callbacks thread runs its callback, and the callback waits for the GVL. send and
	# sendToTarget have a wrapper of their own (QUICKFIX_VIEWS_SESSION_EXCEPTION); disconnect, which calls
	# onLogout on the calling thread, has the generic one.
	acceptor = Quickfix::ThreadedSocketAcceptor.new(Quickfix::SynchronizedApplication.new(acceptorApp), store.call,
	                                                 settings(dir, 'a', acceptor_body(port)), quiet)
	initiator = Quickfix::ThreadedSocketInitiator.new(initiatorApp, store.call, settings(dir, 'i', initiator_body(port)), quiet)
	acceptor.start
	initiator.start
	parked.pop
	if mode == 'send_to_target'
		message = app_message
		Quickfix._forceNextGvlSkip
		puts "sent=#{Quickfix::Session.sendToTarget(message, sid)}"
		puts "toapp=#{acceptorApp.toapp}"
		wait_until(10) { initiatorApp.fromapp >= 1 }
		sleep 0.5
		puts "received=#{initiatorApp.fromapp}"
	else
		session = Quickfix::Session.lookupSession(sid)
		Quickfix._forceNextGvlSkip
		session.disconnect
		puts 'disconnected=true'
		puts "onlogout=#{acceptorApp.logouts}"
	end
	initiator.stop
	acceptor.stop

when 'poll'
	# The same cycle through poll(): a reactor acceptor that shares the SynchronizedApplication reads a raw peer's
	# Logon, and calls fromAdmin through it while the threaded acceptor's connection thread holds its mutex. Every
	# poll() is skipped once, so whichever one reads the Logon would run with the GVL held. The reactor is made,
	# and polled once to open its listener, before the threaded acceptor parks: its constructor calls onCreate
	# through the same mutex, and would wait for the parked callback (HeldMutexTestCase, #239).
	sync = Quickfix::SynchronizedApplication.new(acceptorApp)
	reactorPort = free_port
	reactor = Quickfix::SocketAcceptor.new(sync, store.call, settings(dir, 'r', acceptor_body(reactorPort, 'RACC', 'PEER')), quiet)
	reactor.poll
	acceptor = Quickfix::ThreadedSocketAcceptor.new(sync, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	initiator = Quickfix::ThreadedSocketInitiator.new(initiatorApp, store.call, settings(dir, 'i', initiator_body(port)), quiet)
	acceptor.start
	initiator.start
	parked.pop
	peer = TCPSocket.new('127.0.0.1', reactorPort)
	peer.write(raw_logon('PEER', 'RACC', 1))
	polls = 0
	deadline = Time.now + 15
	until reactor.isLoggedOn || Time.now > deadline
		Quickfix._forceNextGvlSkip
		reactor.poll
		polls += 1
	end
	puts "logged_on=#{reactor.isLoggedOn}"
	puts "polled=#{polls > 0}"
	initiator.stop
	acceptor.stop
	reactor.stop(true)
	peer.close

else
	# The rest need a logged-on pair and no parked callback.
	acceptorApp.on_logon = nil
	acceptor = Quickfix::ThreadedSocketAcceptor.new(acceptorApp, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	initiator = Quickfix::ThreadedSocketInitiator.new(initiatorApp, store.call, settings(dir, 'i', initiator_body(port)), quiet)
	acceptor.start
	initiator.start
	puts "logged_on=#{wait_until(20) { acceptor.isLoggedOn }}"
	session = Quickfix::Session.lookupSession(sid)
	message = app_message
	case mode
	when 'pending_raise', 'masked_raise'
		# A Thread#raise pending at the skip: :on_blocking holds it past the checks of plain Ruby code, and the
		# skip's delivery, a blocking one, delivers it -- the call is never made. Under :never it stays pending
		# through the delivery too: the call is made once and returns, and the raise lands on leaving the block.
		result = nil
		raised = nil
		begin
			Thread.handle_interrupt(MyError => (mode == 'pending_raise' ? :on_blocking : :never)) do
				Thread.current.raise(MyError)
				Quickfix._forceNextGvlSkip
				result = Quickfix::Session.sendToTarget(message, sid)
			end
		rescue MyError, ThreadError => error
			raised = error.class.name
		end
		puts "result=#{result.inspect}"
		puts "raised=#{raised}"
		puts "toapp=#{acceptorApp.toapp}"
		sleep 1
		puts "received=#{initiatorApp.fromapp}"
	when 'raise_resets'
		# A skip whose interrupt raises ends that call, so it leaves nothing skipped in a row: after 100 such calls, a
		# call skipped 100 times in a row still runs. (The 101st raise would not show it: under :on_blocking the raise
		# still pending replaces the cap's ThreadError where the block ends.)
		raised = Hash.new(0)
		100.times do
			begin
				Thread.handle_interrupt(MyError => :on_blocking) do
					Thread.current.raise(MyError)
					Quickfix._forceNextGvlSkip
					Quickfix::Session.sendToTarget(message, sid)
				end
			rescue MyError, ThreadError => error
				raised[error.cause ? "#{error.class.name}<#{error.cause.class.name}" : error.class.name] += 1
			end
		end
		puts "raised=#{raised.sort.map { |name, count| "#{name}:#{count}" }.join(',')}"
		puts "toapp=#{acceptorApp.toapp}"
		Quickfix._forceNextGvlSkip(100)
		puts "after_100=#{(session.isLoggedOn) rescue $!.class.name}"
	when 'depth'
		# A call skipped many times in a row is tried until it runs; past 100 skips in a row the wrapper raises
		# rather than call itself without end, and ends the forced skips with it.
		Quickfix._forceNextGvlSkip(100)
		puts "after_100=#{session.isLoggedOn}"
		Quickfix._forceNextGvlSkip(101)
		puts "after_101=#{(session.isLoggedOn; 'ran') rescue $!.class.name}"
		puts "next=#{session.isLoggedOn}"
	when 'lookup'
		# A skipped call whose result is a view: the retry hands out a view its transport still ends.
		Quickfix._forceNextGvlSkip
		view = Quickfix::Session.lookupSession(sid)
		puts "view=#{view.class.name}"
		puts "view_logged_on=#{view.isLoggedOn}"
		acceptor.close
		puts "after_close=#{(view.isLoggedOn; 'ran') rescue $!.class.name}"
	when 'ended_at_skip'
		# Anything may run where a skip's interrupt is delivered -- a trap handler, another thread. The block
		# given to the seam runs there and closes the transport, ending the session the call was for: the call
		# tried again finds its receiver ended and raises, where one made with the arguments it had would use
		# freed memory.
		Quickfix._forceNextGvlSkip { acceptor.close }
		puts "call=#{(session.isLoggedOn; 'ran') rescue $!.class.name}"
		puts "closed=#{(acceptor.isLoggedOn; 'open') rescue $!.class.name}"
	end
	initiator.stop
	(acceptor.stop rescue nil)
end
puts 'end=true'
