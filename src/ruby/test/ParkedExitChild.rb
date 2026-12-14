# Run by ExitTestCase in a process of its own: a transport whose callback is still running -- parked in onLogon,
# never returning -- when the script ends. The at_exit hook cannot close it, only wait. Ruby then freed a reactor
# transport in no order after its factories and application, crashing in its destructor (#224); a threaded
# transport's stop(), which waits for the callback, held the hook, and the process never ended (#240).
#   ParkedExitChild.rb PORT MODE [EXIT_TIMEOUT [late]]
# MODE: start (SocketAcceptor#start), block (#block on a thread of the script's), poll (a poll() loop on one),
# initiator (SocketInitiator#start against a raw peer here), threaded (ThreadedSocketAcceptor#start),
# threadedinitiator (ThreadedSocketInitiator#start against a raw peer). EXIT_TIMEOUT sets the exit passes' wait.
# late: the callback returns after 4 s, and the script closes the transport after the hook has left it with its
# stop() still running, printing what close() returned or the class of what it raised (#240, #276).
$late = ARGV[3] == 'late'
# Registered before quickfix_ruby's hook, so these run after it: the hook has given up on the transport.
at_exit do
	next unless $late
	result = begin
		$transport.close.inspect
	rescue Exception => e
		e.class.name
	end
	puts "lateClose=#{result}"
end
at_exit { puts 'hookDone' }
require 'quickfix_ruby'
require 'socket'
$stdout.sync = true

port = Integer(ARGV[0])
mode = ARGV[1]
Quickfix._exitTimeout = Float(ARGV[2]) if ARGV[2]

$parked = false
class App < Quickfix::Application
	def onCreate(sessionID); end
	def onLogon(sessionID)
		$parked = true
		$late ? sleep(4) : sleep
	ensure
		# Ruby ends the parked callback when it kills its threads, after every at_exit hook.
		puts 'unwound'
	end
	def onLogout(sessionID); puts 'onLogout'; end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID); end
	def toApp(message, sessionID); end
	def fromApp(message, sessionID); end
end

def settings(body)
	result = Quickfix::SessionSettings.new
	result.setFromString("[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n" + body)
	result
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

store = Quickfix::MemoryStoreFactory.new
logs = Quickfix::ScreenLogFactory.new(false, false, false)
if %w[initiator threadedinitiator].include?(mode)
	server = TCPServer.new('127.0.0.1', port)
	Thread.new do
		peer = server.accept
		peer.readpartial(4096)
		peer.write(logonWire('SV', 'CL'))
		sleep
	end
	kind = mode == 'initiator' ? Quickfix::SocketInitiator : Quickfix::ThreadedSocketInitiator
	transport = kind.new(App.new, store, settings("ConnectionType=initiator\n" \
		"SocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\nReconnectInterval=1\n" \
		"[SESSION]\nBeginString=FIX.4.2\nSenderCompID=CL\nTargetCompID=SV\n"), logs)
	transport.start
else
	kind = mode == 'threaded' ? Quickfix::ThreadedSocketAcceptor : Quickfix::SocketAcceptor
	transport = kind.new(App.new, store, settings("ConnectionType=acceptor\n" \
		"SocketAcceptPort=#{port}\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\nTargetCompID=INI\n"), logs)
	case mode
	when 'start', 'threaded' then transport.start
	when 'block' then Thread.new { transport.block }
	when 'poll' then Thread.new { loop { break unless transport.poll; sleep 0.01 } }
	else abort "unknown mode #{mode}"
	end
	socket = nil
	100.times do
		socket = TCPSocket.new('127.0.0.1', port)
		break
	rescue SystemCallError
		sleep 0.1
	end
	socket.write(logonWire('INI', 'ACC'))
end
deadline = Time.now + 20
sleep 0.05 until $parked || Time.now > deadline
puts "parked=#{$parked}"
$transport = transport
