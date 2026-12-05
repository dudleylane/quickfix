# Run by RunningTestCase in a process of its own (#256, #263): a transport left running between calls -- a threaded
# initiator a poll() has left running, its first poll() having connected the session on a thread of its own, or a
# threaded acceptor block() has left running, its block() having started its listeners and returned. A raw socket is
# the other end of its one FIX.4.2 session, logged on. It prints what it saw as key=value lines. argv: mode.
#   drop                     the last reference is dropped and collected; the session must still answer a TestRequest
#   exit                     the program ends with the initiator running
#   stop_then_drop           stopped first, so the drop collects it
#   block_kill               a block() then takes the initiator over, and its thread is killed: block()'s own thread
#                            stops it
#   kinds                    which transports a poll() pins, and that a pinned one is not deleted; no peer
#   acceptor_drop            drop, for a threaded acceptor block() left running
#   acceptor_exit            exit, for that acceptor
#   acceptor_stop_then_drop  stop_then_drop, for that acceptor
#   acceptor_start_drop      drop, for a threaded acceptor start() left running: start() runs block() on a Ruby thread
#   blocked_kinds            block() pins each threaded acceptor, and a pinned one is not deleted; no peer
# The binding's at_exit hook closes every transport still open at exit. Ruby runs at_exit hooks last registered
# first, and this script registers its own before it requires quickfix, so its own runs after the binding's and
# reports what that one left.
require 'socket'
$stdout.sync = true

mode = ARGV[0]
$peer = nil

at_exit do
	if $peer && %w[drop exit acceptor_drop acceptor_exit acceptor_start_drop].include?(mode)
		puts "peer_saw_logout=#{$peer.logout.pop(timeout: 5) == true}"
	end
	puts 'end=true'
end

require 'quickfix_ruby'

def wire(type, seq, sender, target, *fields)
	message = Quickfix::Message.new
	header = message.getHeader
	header.setField(Quickfix::StringField.new(8, 'FIX.4.2'))
	header.setField(Quickfix::StringField.new(35, type))
	header.setField(Quickfix::StringField.new(49, sender))
	header.setField(Quickfix::StringField.new(56, target))
	header.setField(Quickfix::IntField.new(34, seq))
	header.setField(Quickfix::StringField.new(52, Time.now.utc.strftime('%Y%m%d-%H:%M:%S')))
	fields.each_slice(2) { |tag, value| message.setField(Quickfix::StringField.new(tag, value)) }
	message.toString
end

# The raw end of the session. A thread reads what the initiator sends, and answers its Logout with one, so that a
# graceful stop() completes at once.
class Peer
	attr_reader :logout

	def initialize(socket, me = 'ACC', them = 'INI')
		@socket, @me, @them, @seq, @received, @lock = socket, me, them, 1, +'', Mutex.new
		@changed = ConditionVariable.new
		@logout = Queue.new
		Thread.new { read }
	end

	def deliver(type, *fields)
		@lock.synchronize do
			@socket.write(wire(type, @seq, @me, @them, *fields))
			@seq += 1
		end
	end

	def read
		answered = false
		loop do
			chunk = begin
				@socket.readpartial(4096)
			rescue IOError, SystemCallError
				nil
			end
			@lock.synchronize do
				@received << chunk if chunk
				@changed.broadcast
			end
			break unless chunk
			next if answered || !@received.include?("\x0135=5\x01")
			answered = true
			begin
				deliver('5')
			rescue IOError, SystemCallError
			end
			@logout << true
		end
	end

	def waitFor(marker, seconds)
		deadline = Time.now + seconds
		@lock.synchronize do
			until @received.include?(marker) || Time.now >= deadline
				@changed.wait(@lock, [deadline - Time.now, 0.01].max)
			end
			@received.include?(marker)
		end
	end
end

class App < Quickfix::Application
	attr_reader :logons
	def initialize; super; @logons = Queue.new; end
	def onCreate(sessionID); end
	def onLogon(sessionID); @logons << true; end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID); end
	def toApp(message, sessionID); end
	def fromApp(message, sessionID); end
end

def freePort
	TCPServer.open('127.0.0.1', 0) { |server| server.addr[1] }
end

def initiatorSettings(port, tls = '')
	settings = Quickfix::SessionSettings.new
	settings.setFromString("[DEFAULT]\nConnectionType=initiator\nSocketConnectHost=127.0.0.1\n" \
		"SocketConnectPort=#{port}\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n" \
		"ReconnectInterval=30\n#{tls}[SESSION]\nBeginString=FIX.4.2\nSenderCompID=INI\nTargetCompID=ACC\n")
	settings
end

def acceptorSettings(name, tls)
	settings = Quickfix::SessionSettings.new
	settings.setFromString("[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=#{freePort}\nNonStopSession=Y\n" \
		"UseDataDictionary=N\n#{tls}[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC_#{name}\n" \
		"TargetCompID=INI_#{name}\n")
	settings
end

def collected?(kind = Quickfix::ThreadedSocketInitiator)
	5.times do
		GC.start(full_mark: true, immediate_sweep: true)
		sleep 0.05
	end
	ObjectSpace.each_object(kind).count == 0
end

if mode == 'kinds'
	certs = File.expand_path('../../../bin/cfg/certs', __dir__)
	clientTls = "CertificationAuthoritiesFile=#{certs}/certs/cacert.pem\n" \
		"ClientCertificateFile=#{certs}/127_0_0_1_client.crt\nClientCertificateKeyFile=#{certs}/127_0_0_1_client.key\n"
	serverTls = "ServerCertificateFile=#{certs}/127_0_0_1_server.crt\n" \
		"ServerCertificateKeyFile=#{certs}/127_0_0_1_server.key\n"
	# Nothing listens on the initiators' port: a threaded initiator's connection thread fails to connect and ends, and
	# the initiator still runs, as a poll() left it.
	port = freePort
	initiators = {
		'socket_initiator' => [Quickfix::SocketInitiator, ''],
		'threaded_initiator' => [Quickfix::ThreadedSocketInitiator, ''],
		'ssl_initiator' => [Quickfix::SSLSocketInitiator, clientTls],
		'threaded_ssl_initiator' => [Quickfix::ThreadedSSLSocketInitiator, clientTls],
	}
	acceptors = {
		'socket_acceptor' => [Quickfix::SocketAcceptor, ''],
		'threaded_acceptor' => [Quickfix::ThreadedSocketAcceptor, ''],
		'ssl_acceptor' => [Quickfix::SSLSocketAcceptor, serverTls],
		'threaded_ssl_acceptor' => [Quickfix::ThreadedSSLSocketAcceptor, serverTls],
	}
	kinds = initiators.map { |name, (klass, tls)| [name, klass, initiatorSettings(port, tls)] } +
		acceptors.map { |name, (klass, tls)| [name, klass, acceptorSettings(name, tls)] }
	kinds.each do |name, klass, settings|
		transport = klass.new(App.new, Quickfix::MemoryStoreFactory.new, settings)
		transport.poll
		puts "#{name}_running=#{!transport.isStopped}"
		puts "#{name}_pinned=#{Quickfix._running(transport)}"
		if Quickfix._running(transport)
			# Running, its connection threads may use it: neither close's delete nor the at_exit hook's frees it.
			puts "#{name}_delete_refused=#{Quickfix._destroyInitiator(transport) == false}"
		end
		transport.stop
		puts "#{name}_released=#{!Quickfix._running(transport)}"
		transport.close
		puts "#{name}_closed=true"
	end
	exit
end

if mode == 'blocked_kinds'
	certs = File.expand_path('../../../bin/cfg/certs', __dir__)
	serverTls = "ServerCertificateFile=#{certs}/127_0_0_1_server.crt\n" \
		"ServerCertificateKeyFile=#{certs}/127_0_0_1_server.key\n"
	{
		'threaded_acceptor' => [Quickfix::ThreadedSocketAcceptor, ''],
		'threaded_ssl_acceptor' => [Quickfix::ThreadedSSLSocketAcceptor, serverTls],
	}.each do |name, (klass, tls)|
		transport = klass.new(App.new, Quickfix::MemoryStoreFactory.new, acceptorSettings(name, tls))
		transport.block
		puts "#{name}_running=#{!transport.isStopped}"
		puts "#{name}_pinned=#{Quickfix._running(transport)}"
		# Running, its listener threads may use it: neither close's delete nor the at_exit hook's frees it.
		puts "#{name}_delete_refused=#{Quickfix._destroyAcceptor(transport) == false}"
		transport.stop
		puts "#{name}_released=#{!Quickfix._running(transport)}"
		transport.close
		puts "#{name}_closed=true"
	end
	exit
end

if mode.start_with?('acceptor_')
	port = freePort
	settings = Quickfix::SessionSettings.new
	settings.setFromString("[DEFAULT]\nConnectionType=acceptor\nSocketAcceptPort=#{port}\nNonStopSession=Y\n" \
		"UseDataDictionary=N\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\nTargetCompID=INI\n")
	app = App.new
	acceptor = Quickfix::ThreadedSocketAcceptor.new(app, Quickfix::MemoryStoreFactory.new, settings)
	if mode == 'acceptor_start_drop'
		puts "start_thread_ended=#{!acceptor.start.join(10).nil?}"
	else
		acceptor.block # returns once its listeners are started
	end
	puts "running=#{!acceptor.isStopped}"
	puts "pinned=#{Quickfix._running(acceptor)}"
	socket = nil
	200.times do
		socket = TCPSocket.new('127.0.0.1', port)
		break
	rescue SystemCallError
		sleep 0.05
	end
	$peer = Peer.new(socket, 'INI', 'ACC')
	$peer.deliver('A', 98, '0', 108, '30')
	puts "logged_on=#{app.logons.pop(timeout: 20) == true}"
	case mode
	when 'acceptor_drop', 'acceptor_start_drop'
		acceptor = nil
		puts "collected=#{collected?(Quickfix::ThreadedSocketAcceptor)}"
		$peer.deliver('1', 112, 'after_drop')
		puts "answered_after_drop=#{$peer.waitFor('112=after_drop', 10)}"
	when 'acceptor_stop_then_drop'
		acceptor.stop
		puts "stopped=#{acceptor.isStopped}"
		puts "released=#{!Quickfix._running(acceptor)}"
		acceptor = nil
		puts "collected=#{collected?(Quickfix::ThreadedSocketAcceptor)}"
	end
	exit
end

server = TCPServer.new('127.0.0.1', 0)
app = App.new
initiator = Quickfix::ThreadedSocketInitiator.new(app, Quickfix::MemoryStoreFactory.new,
	initiatorSettings(server.addr[1]))
puts "poll=#{initiator.poll}"
$peer = Peer.new(server.accept)
puts "sent_logon=#{$peer.waitFor("\x0135=A\x01", 20)}"
$peer.deliver('A', 98, '0', 108, '30')
puts "logged_on=#{app.logons.pop(timeout: 20) == true}"
puts "pinned=#{Quickfix._running(initiator)}"

case mode
when 'drop'
	initiator = nil
	puts "collected=#{collected?}"
	$peer.deliver('1', 112, 'after_drop')
	puts "answered_after_drop=#{$peer.waitFor('112=after_drop', 10)}"
when 'stop_then_drop'
	initiator.stop
	puts "stopped=#{initiator.isStopped}"
	puts "released=#{!Quickfix._running(initiator)}"
	initiator = nil
	puts "collected=#{collected?}"
when 'block_kill'
	blocker = Thread.new { initiator.block }
	deadline = Time.now + 20
	sleep 0.01 until Quickfix._initiatorBlocking(initiator) || Time.now > deadline
	puts "blocking=#{Quickfix._initiatorBlocking(initiator)}"
	blocker.kill
	puts "killed=#{!blocker.join(20).nil?}"
	puts "stopped=#{initiator.isStopped}"
	puts "released=#{!Quickfix._running(initiator)}"
end
