# Run by CloseTestCase in a process of its own. #close ends a transport deterministically (#207): it
# stops it and deletes it, so its sessions are unregistered (a later transport for the same SessionID
# then constructs), its factories are let go, and its views end. Each mode prints key=value lines.
require 'quickfix_ruby'
require 'socket'
require 'timeout'
require_relative 'TestPorts'
include TestPorts
$stdout.sync = true

dir, mode = ARGV

class App < Quickfix::Application
	attr_accessor :on_logon, :on_logout, :on_toapp, :on_fromadmin, :on_toadmin
	def onCreate(sessionID); end
	def onLogon(sessionID); @on_logon&.call; end
	def onLogout(sessionID); @on_logout&.call; end
	def toAdmin(message, sessionID); @on_toadmin&.call; end
	def fromAdmin(message, sessionID); @on_fromadmin&.call; end
	def toApp(message, sessionID); @on_toapp&.call; end
	def fromApp(message, sessionID); end
end

def app_message
	msg = Quickfix::Message.new
	msg.getHeader.setField(Quickfix::StringField.new(35, 'D')) # MsgType=D, an app message -> toApp
	msg
end

# A valid FIX.4.2 Logon on the wire (body length and checksum computed by toString), for a raw-socket peer
# that drives a poll()-based acceptor into fromAdmin without a second engine.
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
	msg.respond_to?(:toString) ? msg.toString : msg.to_s
end

class QuietLog < Quickfix::Log
	def clear; end
	def backup; end
	def onIncoming(s); end
	def onOutgoing(s); end
	def onEvent(s); end
end

# Refers to its transport, so the #201 pin keeps it (and its sessions registered) until #close.
class KeepingLogFactory < Quickfix::LogFactory
	attr_accessor :transport
	def create(*args); QuietLog.new; end
	def destroy(log); end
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

quiet = Quickfix::ScreenLogFactory.new(false, false, false)
store = -> { Quickfix::MemoryStoreFactory.new }

case mode
when 'reactor', 'threaded'
	# A factory that refers to its transport keeps it (and ACC->INI registered) until close. After close
	# a second acceptor for the same SessionID constructs; a second close is a no-op; a method raises.
	klass = mode == 'reactor' ? Quickfix::SocketAcceptor : Quickfix::ThreadedSocketAcceptorBase
	port = free_port
	f = KeepingLogFactory.new
	t = klass.new(App.new, store.call, settings(dir, 'a', acceptor_body(port)), f)
	f.transport = t
	t.start
	GC.start
	before = (klass.new(App.new, store.call, settings(dir, 'b', acceptor_body(port)), quiet); 'constructed') rescue $!.class.name
	t.close
	after = (klass.new(App.new, store.call, settings(dir, 'c', acceptor_body(port)), quiet); 'constructed') rescue $!.class.name
	puts "second_before_close=#{before}"
	puts "second_after_close=#{after}"
	puts "second_close=#{t.close.inspect}"
	puts "method_after_close=#{(t.isStopped; 'ok') rescue $!.class.name}"

when 'callback_reactor', 'callback_threaded'
	# onLogon calls close on the transport calling it: it would delete the transport under its own stack,
	# so close raises ThreadError (#207).
	aklass = mode == 'callback_reactor' ? Quickfix::SocketAcceptor : Quickfix::ThreadedSocketAcceptorBase
	iklass = mode == 'callback_reactor' ? Quickfix::SocketInitiator : Quickfix::ThreadedSocketInitiatorBase
	port = free_port
	result = Queue.new
	app = App.new
	acceptor = aklass.new(app, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	app.on_logon = lambda do
		begin
			acceptor.close
			result << 'closed'
		rescue ThreadError => e
			result << "ThreadError: #{e.message[0, 40]}"
		rescue => e
			result << "#{e.class}: #{e.message[0, 40]}"
		end
	end
	initiator = iklass.new(App.new, store.call, settings(dir, 'i', initiator_body(port)), quiet)
	acceptor.start
	initiator.start
	waited = Thread.new { result.pop }
	puts "callback=#{waited.join(30) ? waited.value : 'timed out'}"
	Thread.new { acceptor.stop rescue nil }.join(20)
	Thread.new { initiator.stop rescue nil }.join(20)

when 'logged_on'
	# A logged-on reactor acceptor, closed from another thread: its session is unregistered, so a second
	# acceptor for it constructs.
	port = free_port
	acceptor = Quickfix::SocketAcceptor.new(App.new, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	initiator = Quickfix::SocketInitiator.new(App.new, store.call, settings(dir, 'i', initiator_body(port)), quiet)
	acceptor.start
	initiator.start
	deadline = Time.now + 20
	sleep 0.05 while !acceptor.isLoggedOn && Time.now < deadline
	logged_on = acceptor.isLoggedOn
	initiator.stop
	acceptor.close
	after = (Quickfix::SocketAcceptor.new(App.new, store.call, settings(dir, 'c', acceptor_body(port)), quiet); 'constructed') rescue $!.class.name
	puts "logged_on=#{logged_on}"
	puts "second_after_close=#{after}"

when 'while_block'
	# close while another thread is inside block(): close stops it, so block() returns and the thread
	# is joined before the delete.
	port = free_port
	acceptor = Quickfix::SocketAcceptor.new(App.new, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	blocker = Thread.new { acceptor.block rescue nil }
	sleep 0.05 while acceptor.isStopped && blocker.alive?
	closed = (acceptor.close; 'closed') rescue $!.class.name
	# @quickfixThread is nil here (block ran on `blocker`, not via start), so close joined no start thread;
	# block() returned when close stopped it.
	puts "while_block_close=#{closed}"
	puts "blocker_done=#{!blocker.join(5).nil?}"

when 'sendtotarget'
	# A toApp reached through Session.sendToTarget runs on the caller's own thread, holding the GVL
	# (withGvl's first path). close() from it would delete the transport under sendToTarget's stack -- a
	# use-after-free -- so the in-callback guard makes it raise; sendToTarget then returns, and the
	# transport is still closable from the main thread.
	port = free_port
	app = App.new
	ini = Quickfix::SocketInitiator.new(app, store.call, settings(dir, 'i', initiator_body(port)), quiet)
	callback = nil
	app.on_toapp = lambda { callback = (ini.close; 'closed(no-refusal)') rescue $!.class.name }
	sid = Quickfix::SessionID.new('FIX.4.2', 'INI', 'ACC')
	sent = (Quickfix::Session.sendToTarget(app_message, sid); 'returned') rescue $!.class.name
	puts "callback_close=#{callback}"
	puts "sendtotarget=#{sent}"
	puts "close_from_main=#{(ini.close; 'closed') rescue $!.class.name}"

when 'donotsend'
	# A toApp that raises DoNotSend (which the engine expects) unwinds as a C++ exception through
	# withGvl's in-callback guard. The guard's destructor must decrement, or close() from the main thread
	# afterward would see a callback still in progress and raise. close_from_main succeeds proves it did.
	port = free_port
	app = App.new
	ini = Quickfix::SocketInitiator.new(app, store.call, settings(dir, 'i', initiator_body(port)), quiet)
	app.on_toapp = lambda { raise Quickfix::DoNotSend.new }
	sid = Quickfix::SessionID.new('FIX.4.2', 'INI', 'ACC')
	sent = (Quickfix::Session.sendToTarget(app_message, sid); 'returned') rescue $!.class.name
	puts "donotsend=#{sent}"
	puts "close_from_main=#{(ini.close; 'closed') rescue $!.class.name}"

when 'logout_close'
	# A threaded acceptor logged on, closed from the main thread. close()'s stop() logs the session out,
	# so onLogout runs on the callback thread while main holds the close mutex. Its close() must raise at
	# once -- the in-callback refusal is before the mutex -- rather than block on the mutex, which is held
	# by the main thread whose stop() is joining the connection thread this callback runs for (#111).
	# Without that, main's close() would deadlock.
	port = free_port
	accApp = App.new
	acceptor = Quickfix::ThreadedSocketAcceptorBase.new(accApp, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	initiator = Quickfix::ThreadedSocketInitiatorBase.new(App.new, store.call, settings(dir, 'i', initiator_body(port)), quiet)
	hook = Queue.new
	accApp.on_logout = lambda { hook << ((acceptor.close; 'closed(no-refusal)') rescue $!.class.name) }
	acceptor.start
	initiator.start
	deadline = Time.now + 20
	sleep 0.05 while !acceptor.isLoggedOn && Time.now < deadline
	logged_on = acceptor.isLoggedOn
	main_close = Thread.new { (acceptor.close; 'closed') rescue $!.class.name }
	done = main_close.join(20)
	Thread.new { initiator.stop rescue nil }.join(20)
	puts "logged_on=#{logged_on}"
	puts "logout_close=#{hook.empty? ? 'no-callback' : hook.pop}"
	puts "main_close=#{done ? main_close.value : 'timed out'}"

when 'initiator'
	# close an initiator (the other transport kind): its session unregisters, so a second initiator for it
	# constructs, a method afterward raises, and the pin is released.
	port = free_port
	f = KeepingLogFactory.new
	ini = Quickfix::SocketInitiator.new(App.new, store.call, settings(dir, 'i', initiator_body(port)), f)
	f.transport = ini
	ini.start
	GC.start
	ini.close
	puts "method_after_close=#{(ini.isStopped; 'ok') rescue $!.class.name}"

when 'running'
	# A transport still blocking when close's timeout expires is not deleted: close raises rather than free
	# it under the running block(). block() runs on another thread, held inside a callback it delivers -- a
	# raw peer's Logon reaching fromAdmin, as poll_race holds poll() -- until close(0) has returned: close(0)
	# stops the acceptor, finds block() still running, and raises. Unheld, block() could return in the
	# instant after stop() did, and close(0) then found it stopped and deleted it (#265). Released, the
	# callback returns, the peer's disconnect ends block()'s drain, and a proper close cleans up.
	port = free_port
	parked = Queue.new
	release = Queue.new
	app = App.new
	app.on_fromadmin = lambda { parked.push(true); release.pop }
	acceptor = Quickfix::SocketAcceptor.new(app, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	blocker = Thread.new { acceptor.block rescue nil }
	sleep 0.05 while acceptor.isStopped && blocker.alive?
	sock = nil                                # retry: block() binds the listener, and CI runs under load
	200.times { break if (sock = (TCPSocket.new('127.0.0.1', port) rescue nil)); sleep 0.05 }
	raise 'no listener' unless sock
	sock.write(raw_logon('INI', 'ACC', 1))    # a peer Logon -> fromAdmin on block()'s thread, which parks
	sock.flush
	raise 'no callback' unless parked.pop(timeout: 30)
	running = (acceptor.close(0); 'closed') rescue "#{$!.class}:#{$!.message[0, 30]}"
	release.push(true)
	sock.close rescue nil
	blocker.join(15)
	cleaned = (acceptor.close; 'closed') rescue $!.class.name
	puts "running=#{running}"
	puts "cleaned=#{cleaned}"

when 'refused'
	# A threaded acceptor's block() returns with its listeners running, which pins it, so a delete is refused: the
	# transport lives on, its session owned by it, and nothing it would free is left marked. Stopped, it closes.
	port = free_port
	t = Quickfix::ThreadedSocketAcceptor.new(App.new, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	addresses = Quickfix._transportAddresses(t)
	t.block
	puts "running=#{Quickfix._running(t)}"
	puts "refused=#{Quickfix._destroyTransport(t).inspect}"
	view = Quickfix::Session.lookupSession(Quickfix::SessionID.new('FIX.4.2', 'ACC', 'INI'))
	puts "owned=#{!view.nil? && view.instance_variable_get(:@quickfixOwner).equal?(t)}"
	puts "dying=#{addresses.sum { |address| Quickfix._dyingAt(address) }}"
	t.stop
	puts "closed=#{(t.close; 'closed') rescue $!.class.name}"
	puts "view_after_close=#{(view.getSessionID; 'ran') rescue $!.class.name}"

when 'failed_start'
	# start() on a port already bound fails in the thread #start made; close joins that thread, re-raises
	# the failure -- after deleting the transport (#123) -- and the transport is gone afterward.
	port = free_port
	held = TCPServer.new('127.0.0.1', port)
	acceptor = Quickfix::SocketAcceptor.new(App.new, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	acceptor.start
	sleep 0.5
	failed = (acceptor.close; 'closed(no-error)') rescue $!.class.name
	after = (acceptor.isStopped; 'ok') rescue $!.class.name
	held.close
	puts "failed_start=#{failed}"
	puts "method_after_close=#{after}"

when 'poll_race', 'poll_race_exit'
	# close()/at_exit on one thread while a poll()-driven acceptor is INSIDE a poll()-delivered callback on
	# another (#214). poll() runs the transport without the GVL, so freeing it there frees the Session the
	# poll thread is using -- a use-after-free, as destroying a transport in C++ is. poll() is registered in
	# g_blocking like block(), so the delete does not land under the running poll(): close() reports the
	# transport still running (raises) while the callback is parked, and the at_exit hook leaves it; once the
	# callback returns and the poll loop stops, a plain close() deletes it. Unfixed: close() frees it under
	# the parked callback and the poll thread returns into freed memory (ASan: heap-use-after-free).
	port = free_port
	parked = Queue.new
	release = Queue.new
	app = App.new
	app.on_fromadmin = lambda { parked.push(true); release.pop }
	acceptor = Quickfix::SocketAcceptor.new(app, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	poll_raise = nil
	poller = Thread.new do
		begin
			while acceptor.poll; end            # conformant loop: exits when poll() returns false after stop()
		rescue => e
			poll_raise = e.class.name
		end
	end
	sock = nil                                # retry: the first poll() binds the listener, and CI runs under load
	40.times { break if (sock = (TCPSocket.new('127.0.0.1', port) rescue nil)); sleep 0.05 }
	raise 'no listener' unless sock
	sock.write(raw_logon('INI', 'ACC', 1))    # a peer Logon -> fromAdmin on the poll thread, which parks
	sock.flush
	parked.pop                                # the poll thread is now inside a poll()-delivered callback
	if mode == 'poll_race'
		first = (acceptor.close(2); 'closed(no-refusal)') rescue $!.class.name   # must NOT free under the poll
		release.push(true)                      # let fromAdmin return; the poll loop sees the stop and exits
		joined = poller.join(15)                # 15 s: a logged-on session's #203 drain can take ~5 s under load
		second = (acceptor.close(15); 'closed') rescue $!.class.name
		puts "first_close=#{first}"
		puts "poller_joined=#{!joined.nil?}"    # the conformant loop exited after stop(), not timed out
		puts "poll_raised=#{poll_raise.inspect}"
		puts "second_close=#{second}"
	else                                      # poll_race_exit: resume the poller, then let the at_exit hook run
		release.push(true)
		sleep 0.05
		puts 'exiting_with_poll_active=true'
		exit                                    # at_exit deletes each transport through _closeTransport (isBlocking-gated)
	end
	sock.close rescue nil

when 'poll_kill'
	# Thread#kill a poller parked in a poll()-delivered callback (#214 point 2): the BlockingRegistration guard must
	# unregister as the kill unwinds (#147), so _acceptorBlocking goes false and close() then succeeds. A leaked
	# registration would report the transport forever running and leave it to the finalizer (#105).
	port = free_port
	parked = Queue.new
	app = App.new
	app.on_fromadmin = lambda { parked.push(true); sleep 1_000_000 }   # park until killed
	acceptor = Quickfix::SocketAcceptor.new(app, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	poller = Thread.new do
		Thread.current.report_on_exception = false
		while acceptor.poll; sleep 0.002; end rescue nil
	end
	sock = nil
	40.times { break if (sock = (TCPSocket.new('127.0.0.1', port) rescue nil)); sleep 0.05 }
	raise 'no listener' unless sock
	sock.write(raw_logon('INI', 'ACC', 1)); sock.flush
	parked.pop                                # the poller is inside fromAdmin, registered
	poller.kill
	poller.join(5)
	puts "blocking_after_kill=#{Quickfix._acceptorBlocking(acceptor)}"   # false: the guard unregistered as the kill unwound
	puts "close_after_kill=#{(acceptor.close(5); 'closed') rescue $!.class.name}"
	sock.close rescue nil

when 'poll_throw'
	# A poll() that RAISES must still unregister via the guard (#214 point 2): the RAII guard runs on a C++
	# exception path, not only on Thread#kill. The port is held, so the acceptor's first poll() -- which binds
	# the listener -- raises; afterward the transport is not reported blocking and close() succeeds.
	port = free_port
	held = TCPServer.new('127.0.0.1', port)   # hold the port so poll()'s bind fails
	acceptor = Quickfix::SocketAcceptor.new(App.new, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	raised = (acceptor.poll; 'no-raise') rescue $!.class.name
	puts "poll_raised=#{raised}"
	puts "blocking_after_throw=#{Quickfix._acceptorBlocking(acceptor)}"   # false: the guard unregistered on the unwind
	puts "close_after_throw=#{(acceptor.close(5); 'closed') rescue $!.class.name}"
	held.close

when 'raised_into_start', 'raised_into_start_at_exit'
	# The script ends start's thread with an exception of Ruby's own. close deletes the transport and then raises that
	# exception, as it does a failed start's, and the exit hook deletes it too (#386). Left undeleted, Ruby freed it in
	# any order at exit, and the process crashed there every other time.
	acceptor = Quickfix::SocketAcceptor.new(App.new, store.call, settings(dir, 'a', acceptor_body(free_port)), quiet)
	thread = acceptor.start
	thread.report_on_exception = false
	thread.raise(IOError, 'raised by the script')
	ended = (thread.join(20); 'no exception') rescue $!.class.name
	puts "start_ended_with=#{ended}"
	if mode == 'raised_into_start'
		puts "close=#{(acceptor.close; 'closed') rescue $!.class.name}"
		puts "method_after_close=#{(acceptor.isStopped; 'ok') rescue $!.class.name}"
	else
		Quickfix._closeAtExit
		puts "deleted_by_the_hook=#{Quickfix._released(acceptor)}"
	end

when 'timeout_in_close'
	# What is raised into the thread that closes, a Timeout's here, goes on at once: close keeps only what ended start's
	# thread until the transport is deleted (#386). A callback holds that thread meanwhile.
	port = free_port
	parked, release = Queue.new, Queue.new
	app = App.new
	app.on_fromadmin = lambda { parked.push(true); release.pop(timeout: 30) }
	acceptor = Quickfix::SocketAcceptor.new(app, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	acceptor.start
	sock = nil
	40.times { break if (sock = (TCPSocket.new('127.0.0.1', port) rescue nil)); sleep 0.05 }
	raise 'no listener' unless sock
	sock.write(raw_logon('INI', 'ACC', 1)); sock.flush
	parked.pop
	begun = Time.now
	puts "close=#{(Timeout.timeout(0.5) { acceptor.close(8) }; 'closed') rescue $!.class.name}"
	puts "at_once=#{Time.now - begun < 5}"
	sock.close # a peer that answers no Logout would hold the next close up
	release.push(true)
	puts "second_close=#{(acceptor.close; 'closed') rescue $!.class.name}"

when 'closed_during_start'
	# close on another thread deletes the transport while start waits for its thread to begin: between start's two
	# questions, whether that thread lives and whether the transport is stopped. The second then raises
	# ObjectPreviouslyDeleted, which start takes for the end of its wait (#222); it asked for FIX's RuntimeError, which
	# that is not (#386).
	{ 'acceptor' => [Quickfix::SocketAcceptor, acceptor_body(free_port)],
	  'initiator' => [Quickfix::SocketInitiator, initiator_body(free_port)] }.each do |name, (klass, body)|
		asked, closed = Queue.new, Queue.new
		starter = Thread.current
		transport = Class.new(klass) do
			define_method(:isStopped) do
				if starter && Thread.current.equal?(starter)
					starter = nil
					asked.push(true)
					closed.pop(timeout: 20)
				end
				super()
			end
			define_method(:block) { true } # as one that a stop has cancelled
		end.new(App.new, store.call, settings(dir, name, body), quiet)
		closer = Thread.new { asked.pop(timeout: 20); transport.close; closed.push(true) }
		puts "#{name}_start=#{transport.start.class rescue $!.class.name}"
		closer.join(20)
	end

when 'poll_race_initiator'
	# The Initiator::poll %exception and the _initiatorBlocking predicate close() uses for an initiator (#214):
	# a poll-driven initiator parked in a poll()-delivered toAdmin (its outgoing Logon), closed from another
	# thread, must not be freed under the poll.
	port = free_port
	peer = TCPServer.new('127.0.0.1', port)
	accepter = Thread.new { loop { (peer.accept rescue break) } }   # accept the TCP connect; never reply
	parked = Queue.new
	release = Queue.new
	app = App.new
	app.on_toadmin = lambda { parked.push(true); release.pop }      # park in the outgoing Logon on the poll thread
	ini = Quickfix::SocketInitiator.new(app, store.call, settings(dir, 'i', initiator_body(port)), quiet)
	poll_raise = nil
	poller = Thread.new do
		Thread.current.report_on_exception = false
		begin
			while ini.poll; sleep 0.002; end
		rescue => e
			poll_raise = e.class.name
		end
	end
	parked.pop                                # the poller is inside toAdmin (registered), _initiatorBlocking true
	first = (ini.close(2); 'closed(no-refusal)') rescue $!.class.name
	release.push(true)
	joined = poller.join(15)
	second = (ini.close(15); 'closed') rescue $!.class.name
	peer.close rescue nil
	accepter.kill
	puts "first_close=#{first}"
	puts "poller_joined=#{!joined.nil?}"
	puts "poll_raised=#{poll_raise.inspect}"
	puts "second_close=#{second}"

when 'poll_unparked'
	# The ordinary case: a conformant `while acc.poll` loop with a peer logged on, closed from another thread
	# (#214). On master this UAFs (close lands mid-pass, FieldBase::getTag). Fixed: close() does not free under a
	# running poll(), so it either waits out the brief pass then deletes, or deletes between passes and the next
	# poll() raises ObjectPreviouslyDeleted -- never a corrupt read. close() succeeds, the poll loop ends clean.
	port = free_port
	logged = Queue.new
	app = App.new
	app.on_logon = lambda { logged.push(true) }
	acceptor = Quickfix::SocketAcceptor.new(app, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	poll_raise = nil
	poller = Thread.new do
		Thread.current.report_on_exception = false
		begin
			while acceptor.poll; sleep 0.002; end
		rescue => e
			poll_raise = e.class.name
		end
	end
	sock = nil
	40.times { break if (sock = (TCPSocket.new('127.0.0.1', port) rescue nil)); sleep 0.05 }
	raise 'no listener' unless sock
	sock.write(raw_logon('INI', 'ACC', 1)); sock.flush
	logged.pop                                # the session is logged on; the poller is actively polling it
	closed = (acceptor.close(15); 'closed') rescue $!.class.name
	joined = poller.join(15)
	sock.close rescue nil
	puts "close_unparked=#{closed}"
	puts "poller_joined=#{!joined.nil?}"
	puts "poll_raised=#{poll_raise.inspect}"   # nil (loop ended on stop) or ObjectPreviouslyDeleted (deleted between passes)

when 'start_drain_close'
	# close() on another thread while start's block() finishes a poll()-path stop (#222). The restart runs that stop's
	# drain first -- its Logout goes out through toAdmin, parked here -- and close()'s stop() lands while the transport
	# is still stopped. It cancels the start: block() returns once the drain is done, start's wait ends, and close()
	# deletes a stopped transport. Before, the stop() was lost: block() went on to run the transport, close() waited
	# out its timeout and raised, and the transport ran on.
	port = free_port
	logged = Queue.new
	parked = Queue.new
	release = Queue.new
	armed = false
	app = App.new
	app.on_logon = lambda { logged.push(true) }
	app.on_toadmin = lambda { if armed then armed = false; parked.push(true); release.pop end }
	acceptor = Quickfix::SocketAcceptor.new(app, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	acceptor.poll                                # binds the listener
	sock = TCPSocket.new('127.0.0.1', port)
	sock.write(raw_logon('INI', 'ACC', 1)); sock.flush
	deadline = Time.now + 10
	acceptor.poll while logged.empty? && Time.now < deadline
	puts "logged_on=#{!logged.empty?}"
	acceptor.stop                                # the drain is left to poll(), which is not called again
	armed = true
	start_result = nil
	starter = Thread.new do
		start_result = (acceptor.start.join(10) ? 'returned' : 'still_running') rescue $!.class.name
	end
	puts "parked=#{!parked.pop(timeout: 20).nil?}"
	close_result = nil
	closer = Thread.new { close_result = (acceptor.close(2); 'closed') rescue $!.class.name }
	sleep 0.5                                    # close()'s stop() has landed on the still-stopped transport
	release.push(true)
	puts "closer_joined=#{!closer.join(15).nil?}"
	puts "starter_joined=#{!starter.join(15).nil?}"
	puts "close=#{close_result}"
	puts "start=#{start_result}"                 # start returned its thread, whose block() returned
	(acceptor.close(15) rescue nil) unless close_result == 'closed'
	sock.close rescue nil

when 'initiator_start_drain_close'
	# The same for an initiator (#221): start's block() finishes the poll()-path stop's drain first -- its Logout goes
	# out through toAdmin, parked here -- and close()'s stop() lands while the transport is still stopped. It cancels
	# the start: block() returns once the drain is done, start's wait ends, and close() deletes a stopped transport.
	# The peer is a raw listening socket; closing it ends the drain at once.
	server = TCPServer.new('127.0.0.1', 0)
	port = server.addr[1]
	logged = Queue.new
	parked = Queue.new
	release = Queue.new
	armed = false
	app = App.new
	app.on_logon = lambda { logged.push(true) }
	app.on_toadmin = lambda { if armed then armed = false; parked.push(true); release.pop end }
	initiator = Quickfix::SocketInitiator.new(app, store.call, settings(dir, 'i', initiator_body(port)), quiet)
	peer = nil
	received = String.new(encoding: Encoding::BINARY)
	deadline = Time.now + 10
	while logged.empty? && Time.now < deadline
		initiator.poll
		if peer.nil?
			accepted = server.accept_nonblock(exception: false)
			peer = accepted unless accepted == :wait_readable
		elsif !received.include?("\x0135=A\x01".b)
			chunk = peer.read_nonblock(4096, exception: false)
			received << chunk if chunk.is_a?(String)
			if received.include?("\x0135=A\x01".b)
				peer.write(raw_logon('ACC', 'INI', 1)); peer.flush
			end
		end
		sleep 0.01
	end
	puts "logged_on=#{!logged.empty?}"
	initiator.stop                               # the drain is left to poll(), which is not called again
	armed = true
	start_result = nil
	starter = Thread.new do
		start_result = (initiator.start.join(10) ? 'returned' : 'still_running') rescue $!.class.name
	end
	puts "parked=#{!parked.pop(timeout: 20).nil?}"
	close_result = nil
	closer = Thread.new { close_result = (initiator.close(2); 'closed') rescue $!.class.name }
	sleep 0.5                                    # close()'s stop() has landed on the still-stopped transport
	release.push(true)
	peer&.close
	puts "closer_joined=#{!closer.join(15).nil?}"
	puts "starter_joined=#{!starter.join(15).nil?}"
	puts "close=#{close_result}"
	puts "start=#{start_result}"                 # start returned its thread, whose block() returned
	(initiator.close(15) rescue nil) unless close_result == 'closed'
	server.close rescue nil

when 'stop_skip_acc', 'stop_skip_ini', 'close_skip_acc', 'close_skip_ini', 'stop_skip_reactor'
	# #220: a stop()/close() whose rb_thread_call_without_gvl2 is skipped (an interrupt already pending)
	# would, on master, run with the GVL HELD and deadlock a threaded transport -- onStop joins the
	# connection threads while holding the GVL, and their graceful-Logout callbacks (toAdmin, onLogout)
	# wait for their "quickfix callbacks" threads, which need the GVL. The fix reports the skip and the
	# Ruby stop() retry re-runs it GVL-released. Quickfix._forceNextGvlSkip forces the skip on the next
	# wrapped call; the stop/close below is that call (no wrapped call between), and it must RETURN -- a
	# regression hangs GVL-held and the parent kills on timeout. For stop, isStopped afterward proves it
	# actually ran, not a vacuous false-return (a retry-removed build leaves it false). The reactor path is
	# a bounded stall on master, not a deadlock, and the fix returns at once: it shows stop still works there.
	reactor = (mode == 'stop_skip_reactor')
	closing = mode.start_with?('close')
	ini_target = mode.end_with?('ini')
	aklass = reactor ? Quickfix::SocketAcceptor : Quickfix::ThreadedSocketAcceptorBase
	iklass = reactor ? Quickfix::SocketInitiator : Quickfix::ThreadedSocketInitiatorBase
	port = free_port
	acceptor = aklass.new(App.new, store.call, settings(dir, 'a', acceptor_body(port)), quiet)
	initiator = iklass.new(App.new, store.call, settings(dir, 'i', initiator_body(port)), quiet)
	acceptor.start
	initiator.start
	target = ini_target ? initiator : acceptor
	other = ini_target ? acceptor : initiator
	deadline = Time.now + 20
	sleep 0.05 while !target.isLoggedOn && Time.now < deadline
	puts "logged_on=#{target.isLoggedOn}"
	Quickfix._forceNextGvlSkip                 # the next wrapped call -- the stop/close below -- skips
	if closing
		puts "operation=#{(target.close; 'closed') rescue $!.class.name}"
	else
		puts "operation=#{(target.stop; 'stopped') rescue $!.class.name}"
		puts "stopped=#{target.isStopped}"       # true only if stop actually ran (a build without the retry: false)
	end
	Thread.new { other.stop rescue nil }.join(20)
end

puts "pins=#{Quickfix._quickfixPinCount}"
