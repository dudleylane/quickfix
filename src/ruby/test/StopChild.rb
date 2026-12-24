# Run by StopTestCase in a process of its own: a threaded transport stopped from one of its callbacks. The callback
# runs on a Ruby thread of the binding's while the transport's engine thread waits for it (#104), and the stop runs on
# that engine thread (#266), which it leaves running until a later stop joins it (#255). So the transport stays pinned
# until then (#269). Each mode prints key=value lines; a hang is killed by the parent.
#
#   own-acceptor, own-initiator: a threaded acceptor or initiator stops itself from its onLogon, unforced.
#   own-sslacceptor, own-sslinitiator: the same over TLS, forced.
#   other: one threaded acceptor's fromApp stops another, whose session is logged on.
#   thread: onLogon stops its acceptor from a Ruby thread of its own.
#   kill: the callback's Ruby thread is killed while its stop runs.
#   exit: the program ends while a callback's stop runs.
#   spawner, spawner-unrescued: the binding runs a connection's first callback itself, as when no thread can be made
#     for it (Quickfix._forceNextSpawnFailure), while another connection's waits for it. There stop raises
#     ThreadError, rescued or let out of the callback, which ends the process with status 1 (#112).
require 'quickfix_ruby'
require 'socket'
$stdout.sync = true

dir, port, mode = ARGV

class App < Quickfix::Application
	attr_accessor :onLogonHook, :fromAdminHook, :fromAppHook
	def onCreate(sessionID); end
	def onLogon(sessionID); @onLogonHook&.call; end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID)
		@fromAdminHook&.call if message.getHeader.getField(35) == 'A'
	end
	def toApp(message, sessionID); end
	def fromApp(message, sessionID); @fromAppHook&.call; end
end

certs = File.expand_path('../../../bin/cfg/certs', __dir__)
SERVER_TLS = "ServerCertificateFile=#{certs}/127_0_0_1_server.crt\nServerCertificateKeyFile=#{certs}/127_0_0_1_server.key\n"
CLIENT_TLS = "CertificationAuthoritiesFile=#{certs}/certs/cacert.pem\nClientCertificateFile=#{certs}/127_0_0_1_client.crt\n" \
	"ClientCertificateKeyFile=#{certs}/127_0_0_1_client.key\n"

def settings(dir, name, body)
	File.write("#{dir}/#{name}.cfg", "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nReconnectInterval=1\n" \
		"HeartBtInt=600\nBeginString=FIX.4.2\n" + body)
	Quickfix::SessionSettings.new("#{dir}/#{name}.cfg")
end

def acceptorSettings(dir, name, port, sender, targets, tls = '')
	settings(dir, name, "ConnectionType=acceptor\nSocketAcceptPort=#{port}\nSenderCompID=#{sender}\n#{tls}" +
		targets.map { |target| "[SESSION]\nTargetCompID=#{target}\n" }.join)
end

def initiatorSettings(dir, name, port, sender, target, tls = '')
	settings(dir, name, "ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\n#{tls}" \
		"[SESSION]\nSenderCompID=#{sender}\nTargetCompID=#{target}\n")
end

def wait_for(seconds)
	deadline = Time.now + seconds
	sleep 0.05 until (ok = yield) || Time.now > deadline
	ok
end

# Stops transport from the callback, and reports how it went: whether it returned, how long it took, and whether the
# transport was stopped and still pinned once it had.
def stopInCallback(transport, result, *args)
	started = Time.now
	begin
		transport.stop(*args)
		result << "returned seconds=#{format('%.1f', Time.now - started)} stopped=#{transport.isStopped} " \
			"pinned=#{Quickfix._running(transport)} thread=#{Thread.current.name}"
	rescue ThreadError => error
		result << "ThreadError: #{error.message}"
	end
end

def report(result, seconds)
	line = result.pop(timeout: seconds)
	puts "callback=#{line || 'timed out'}"
	(line || '').split.each { |field| puts "callback_#{field}" if field.include?('=') }
end

store = Quickfix::MemoryStoreFactory.new
quiet = Quickfix::ScreenLogFactory.new(false, false, false)
result = Queue.new

case mode
when 'own-acceptor', 'own-sslacceptor', 'own-initiator', 'own-sslinitiator', 'kill', 'exit'
	tls = mode.include?('ssl')
	if mode.include?('initiator')
		app = App.new
		peer = (tls ? Quickfix::SSLSocketAcceptor : Quickfix::SocketAcceptor).new(App.new, store,
			acceptorSettings(dir, 'peer', port, 'ACC', ['INI'], tls ? SERVER_TLS : ''), quiet)
		transport = (tls ? Quickfix::ThreadedSSLSocketInitiator : Quickfix::ThreadedSocketInitiator).new(app, store,
			initiatorSettings(dir, 'transport', port, 'INI', 'ACC', tls ? CLIENT_TLS : ''), quiet)
	else
		app = App.new
		transport = (tls ? Quickfix::ThreadedSSLSocketAcceptor : Quickfix::ThreadedSocketAcceptor).new(app, store,
			acceptorSettings(dir, 'transport', port, 'ACC', ['INI'], tls ? SERVER_TLS : ''), quiet)
		peer = (tls ? Quickfix::SSLSocketInitiator : Quickfix::SocketInitiator).new(App.new, store,
			initiatorSettings(dir, 'peer', port, 'INI', 'ACC', tls ? CLIENT_TLS : ''), quiet)
	end
	# Forced over TLS, and when killed or ended meanwhile: only the acceptor's own wait then, up to 5 s (#260).
	force = mode.include?('ssl') || mode == 'kill' || mode == 'exit' ? [true] : []
	worker = Queue.new
	app.onLogonHook = lambda do
		worker << Thread.current
		stopInCallback(transport, result, *force)
		# Printed from the callback, which the at_exit hook's stop waits for.
		puts "callback_during_exit=#{result.pop}" if mode == 'exit'
	end
	transport.start
	peer.start
	callbackThread = worker.pop(timeout: 30)
	case mode
	when 'kill'
		sleep 1 # into the stop
		callbackThread.kill
		puts "callback_thread_ended=#{callbackThread.join(30) ? true : false}"
		puts "callback_thread_status=#{callbackThread.status.inspect}"
		puts "callback=#{result.empty? ? 'none' : result.pop}"
		puts "stopped=#{wait_for(30) { transport.isStopped }}"
	when 'exit'
		sleep 0.5 # into the stop; the at_exit hook then stops and deletes both transports
		puts "exiting=true"
		exit
	else
		report(result, 40)
	end
	# A threaded initiator's block() returns once the stop has stopped it, on the thread #start made: its return must
	# not release the pin either.
	startThread = transport.instance_variable_get(:@quickfixThread)
	puts "start_thread_ended=#{startThread.join(15) ? true : false}"
	puts "pinned_after_callback=#{Quickfix._running(transport)}"
	started = Time.now
	transport.stop
	puts "second_stop_seconds=#{format('%.1f', Time.now - started)}"
	puts "pinned_after_second_stop=#{Quickfix._running(transport)}"
	peer.stop
	puts "stopped=#{transport.isStopped}"

when 'other'
	port2 = TCPServer.open('127.0.0.1', 0) { |server| server.addr[1] }
	appA = App.new
	a = Quickfix::ThreadedSocketAcceptor.new(appA, store, acceptorSettings(dir, 'a', port, 'ACCA', ['INI1']), quiet)
	b = Quickfix::ThreadedSocketAcceptor.new(App.new, store, acceptorSettings(dir, 'b', port2, 'ACCB', ['INI2']), quiet)
	peer = Quickfix::SocketInitiator.new(App.new, store, settings(dir, 'peer', "ConnectionType=initiator\n" \
		"SocketConnectHost=127.0.0.1\n[SESSION]\nSenderCompID=INI1\nTargetCompID=ACCA\nSocketConnectPort=#{port}\n" \
		"[SESSION]\nSenderCompID=INI2\nTargetCompID=ACCB\nSocketConnectPort=#{port2}\n"), quiet)
	appA.fromAppHook = -> { stopInCallback(b, result) }
	a.start
	b.start
	peer.start
	# The sender itself too: what it sends before it has read a's answer to its Logon is stored, and never sent (#315).
	# peer.isLoggedOn would be true with either of its sessions on.
	sender = Quickfix::SessionID.new('FIX.4.2', 'INI1', 'ACCA')
	puts "logged_on=#{wait_for(20) { a.isLoggedOn && b.isLoggedOn && Quickfix::Session.lookupSession(sender).isLoggedOn }}"
	order = Quickfix::Message.new
	order.getHeader.setField(Quickfix::StringField.new(35, 'D'))
	order.setField(Quickfix::StringField.new(11, 'S1'))
	Quickfix::Session.sendToTarget(order, sender)
	report(result, 40)
	puts "a_running=#{!a.isStopped}"
	puts "a_pinned=#{Quickfix._running(a)}"
	a.stop
	peer.stop
	puts "stopped=#{a.isStopped && b.isStopped}"

when 'thread'
	app = App.new
	acceptor = Quickfix::ThreadedSocketAcceptor.new(app, store, acceptorSettings(dir, 'a', port, 'ACC', ['INI']), quiet)
	initiator = Quickfix::SocketInitiator.new(App.new, store, initiatorSettings(dir, 'i', port, 'INI', 'ACC'), quiet)
	app.onLogonHook = -> { Thread.new { acceptor.stop; result << 'stopped' } }
	acceptor.start
	initiator.start
	puts "callback=#{result.pop(timeout: 30) || 'timed out'}"
	initiator.stop
	puts "stopped=#{acceptor.isStopped && initiator.isStopped}"

when 'spawner', 'spawner-unrescued'
	# Two connections. The first callback to reach the spawner is one connection's Logon fromAdmin, which the spawner
	# runs itself; it waits a second, while the other connection's first callback waits for the spawner to make its
	# thread, and then stops the acceptor. Run, that stop would join the other connection's thread, which waits for
	# the spawner, which waits for the stop.
	sessions = mode == 'spawner' ? %w[INI1 INI2] : %w[INI1]
	app = App.new
	acceptor = Quickfix::ThreadedSocketAcceptor.new(app, store, acceptorSettings(dir, 'a', port, 'ACC', sessions), quiet)
	initiator = Quickfix::SocketInitiator.new(App.new, store, settings(dir, 'i', "ConnectionType=initiator\n" \
		"SocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\nTargetCompID=ACC\n" +
		sessions.map { |sender| "[SESSION]\nSenderCompID=#{sender}\n" }.join), quiet)
	first = Mutex.new
	app.fromAdminHook = lambda do
		next unless first.try_lock
		if mode == 'spawner'
			sleep 1
			result << "#{Thread.current.name}: #{(acceptor.stop; 'returned') rescue "#{$!.class}: #{$!.message}"}"
		else
			acceptor.stop
		end
	end
	acceptor.start
	Quickfix._forceNextSpawnFailure
	initiator.start
	puts "callback=#{result.pop(timeout: 30) || 'timed out'}"
	logged_on = lambda do
		sessions.all? { |s| Quickfix::Session.lookupSession(Quickfix::SessionID.new('FIX.4.2', 'ACC', s))&.isLoggedOn }
	end
	puts "logged_on=#{wait_for(20) { logged_on.call }}"
	initiator.stop
	acceptor.stop
	puts "stopped=#{acceptor.isStopped && initiator.isStopped}"
end
puts 'end=true'
