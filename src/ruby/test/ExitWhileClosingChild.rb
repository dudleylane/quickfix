# Run by ExitTestCase in a process of its own (#276): a thread's close() of a logged-on acceptor is still stopping it
# when the exit pass runs. The acceptor's peer here is a raw FIX client that never answers the Logout, so close()'s
# stop() waits for it until the peer drops the connection. The pass took the transport without close()'s mutex: its
# own stop() returned with close()'s, and then one of them deleted the transport while the other finished, which
# raised in close() that the transport was still running, or read it after its delete. The pass now leaves a
# transport whose close() is running to that close(), and at exit to the pass on EXIT_PASS, which runs once Ruby has
# ended the closing thread.
#   ExitWhileClosingChild.rb PORT MODE FAMILY
# MODE: pass (the pass, called here while close() runs; then the peer drops, and close() finishes), exit (the
# script ends while close() runs; this at_exit hook, registered before the binding's and so run after it, drops the
# peer), or fiber (no close(): a fiber that never resumes holds the mutex, as one a Fiber scheduler suspended inside
# close() would; the hook's pass leaves the transport, and the last pass, which no live thread can race, closes it
# without the mutex). FAMILY: reactor (SocketAcceptor) or threaded (ThreadedSocketAcceptor).
at_exit do
	puts 'hookDone'
	$peer&.close
end
require 'quickfix_ruby'
require 'socket'
$stdout.sync = true

port = Integer(ARGV[0])
mode = ARGV[1]
family = ARGV[2]

class App < Quickfix::Application
	def onCreate(sessionID); end
	def onLogon(sessionID); end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID); end
	def toApp(message, sessionID); end
	def fromApp(message, sessionID); end
end

class QuietLog < Quickfix::Log
	def clear; end
	def backup; end
	def onIncoming(s); end
	def onOutgoing(s); end
	def onEvent(s); end
end

# Says when the transport's delete destroys a Log -- the transport's own, then its session's -- and on which thread.
class TellingLogFactory < Quickfix::LogFactory
	def create(*args); QuietLog.new; end
	def destroy(log); puts "logDestroyed=#{Thread.current == Thread.main ? 'main' : 'other'}"; end
end

def logonWire(sender, target)
	message = Quickfix::Message.new
	header = message.getHeader
	header.setField(Quickfix::StringField.new(8, 'FIX.4.2'))
	header.setField(Quickfix::StringField.new(35, 'A'))
	header.setField(Quickfix::StringField.new(49, sender))
	header.setField(Quickfix::StringField.new(56, target))
	header.setField(Quickfix::IntField.new(34, 1))
	header.setField(Quickfix::StringField.new(52, Time.now.utc.strftime('%Y%m%d-%H:%M:%S')))
	message.setField(Quickfix::IntField.new(98, 0))
	message.setField(Quickfix::IntField.new(108, 30))
	message.toString
end

settings = Quickfix::SessionSettings.new
# LogoutTimeout outlasts the 10 s stop() waits for the logout: only the peer's drop ends that wait early.
settings.setFromString("[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\nLogoutTimeout=30\n" \
	"ConnectionType=acceptor\nSocketAcceptPort=#{port}\n" \
	"[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\nTargetCompID=INI\n")
klass = family == 'threaded' ? Quickfix::ThreadedSocketAcceptor : Quickfix::SocketAcceptor
acceptor = klass.new(App.new, Quickfix::MemoryStoreFactory.new, settings, TellingLogFactory.new)
acceptor.start
peer = nil
100.times do
	peer = TCPSocket.new('127.0.0.1', port)
	break
rescue SystemCallError
	sleep 0.1
end
peer.write(logonWire('INI', 'ACC'))
deadline = Time.now + 20
sleep 0.05 until acceptor.isLoggedOn || Time.now > deadline
puts "loggedOn=#{acceptor.isLoggedOn}"

if mode == 'fiber'
	peer.close
	sleep 0.05 while acceptor.isLoggedOn && Time.now < deadline
	holder = Fiber.new do
		acceptor.instance_variable_get(:@quickfixCloseMutex).lock
		Fiber.yield
	end
	holder.resume
	# And one no close() holds, which the hook's pass closes, and lets go of: a close() then returns.
	idleSettings = Quickfix::SessionSettings.new
	idleSettings.setFromString("[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nConnectionType=acceptor\n" \
		"SocketAcceptPort=#{port}\n[SESSION]\nBeginString=FIX.4.4\nSenderCompID=IDLE\nTargetCompID=NONE\n")
	idle = Quickfix::SocketAcceptor.new(App.new, Quickfix::MemoryStoreFactory.new, idleSettings)
	Quickfix._closeAtExit
	puts "releasedAfterPass=#{Quickfix._released(acceptor)}"
	puts "idleReleasedAfterPass=#{Quickfix._released(idle)}"
	puts "idleClose=#{(idle.close.inspect rescue $!.class.name)}"
	Quickfix._closeAtExit([], true)
	puts "releasedAfterLastPass=#{Quickfix._released(acceptor)}"
	exit
end

closer = Thread.new do
	result = begin
		acceptor.close.inspect
	rescue Exception => e
		e.class.name
	end
	puts "close=#{result}"
	puts "released=#{Quickfix._released(acceptor)}"
end

# close()'s stop() logs the session out and waits for the reply: once the Logout reaches the peer, close() holds
# its mutex and is inside that wait.
received = +''
deadline = Time.now + 20
begin
	until received.include?("\x0135=5\x01") || Time.now > deadline
		received << peer.readpartial(4096) if IO.select([peer], nil, nil, 0.5)
	end
rescue IOError, SystemCallError
end
puts "logoutSent=#{received.include?("\x0135=5\x01")}"
if mode == 'pass'
	Quickfix._closeAtExit
	puts "releasedAfterPass=#{Quickfix._released(acceptor)}"
	peer.close
	closer.join(30)
else
	$peer = peer
end
