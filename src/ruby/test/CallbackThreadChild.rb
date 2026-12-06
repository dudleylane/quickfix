# Run by CallbackThreadTestCase in a process of its own. A threaded transport's engine threads -- each connection's,
# and the transport's own -- cannot run Ruby, so each one's callbacks run on a Ruby thread of its own, "quickfix
# callbacks", which the binding's "quickfix spawner" thread makes at the engine thread's first callback, and which
# ends once the engine thread has ended (#104). Each mode prints key=value lines; a hang is killed by the parent.
#
#   connections: a reactor initiator logs eight sessions on to a ThreadedSocketAcceptor, each on a connection of its
#     own, and then off again. Each connection's callbacks run on a thread of its own, and each of those threads ends
#     once its connection has, while the acceptor runs on.
#   fallback: the spawner cannot make a connection's first thread (_forceNextSpawnFailure). It runs that callback
#     itself rather than skip it, and the connection's next callback gets a thread of its own.
require 'quickfix_ruby'
require 'socket'
$stdout.sync = true

dir, mode = ARGV
SESSIONS = 8

# The acceptor's application: records the thread each Logon's fromAdmin and each onLogon ran on.
class App < Quickfix::Application
	attr_reader :threads

	def initialize
		super
		@threads = Queue.new
	end

	def onCreate(sessionID); end
	def onLogon(sessionID); @threads << [:onLogon, Thread.current]; end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID)
		@threads << [:fromAdmin, Thread.current] if message.getHeader.getField(35) == 'A'
	end
	def toApp(message, sessionID); end
	def fromApp(message, sessionID); end
end

class NoOpApp < Quickfix::Application
	def onCreate(sessionID); end
	def onLogon(sessionID); end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID); end
	def toApp(message, sessionID); end
	def fromApp(message, sessionID); end
end

def settings(dir, name, body)
	File.write("#{dir}/#{name}.cfg", "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nReconnectInterval=1\n" \
		"HeartBtInt=600\nBeginString=FIX.4.2\n" + body)
	Quickfix::SessionSettings.new("#{dir}/#{name}.cfg")
end

def threads_named(name)
	Thread.list.select { |thread| thread.name == name }
end

def wait_for(seconds)
	deadline = Time.now + seconds
	until (ok = yield) || Time.now > deadline
		sleep 0.05
	end
	ok
end

def drain(queue)
	items = []
	items << queue.pop until queue.empty?
	items
end

def logged_on(count)
	(1..count).count { |i| Quickfix::Session.lookupSession(Quickfix::SessionID.new('FIX.4.2', 'ACC', "INI#{i}")).isLoggedOn }
end

port = TCPServer.open('127.0.0.1', 0) { |server| server.addr[1] }
count = mode == 'connections' ? SESSIONS : 1
app = App.new
quiet = Quickfix::ScreenLogFactory.new(false, false, false)
acceptor = Quickfix::ThreadedSocketAcceptor.new(app, Quickfix::MemoryStoreFactory.new, settings(dir, 'acceptor',
	"ConnectionType=acceptor\nSocketAcceptPort=#{port}\nSenderCompID=ACC\n" +
	(1..count).map { |i| "[SESSION]\nTargetCompID=INI#{i}\n" }.join), quiet)
initiator = Quickfix::SocketInitiator.new(NoOpApp.new, Quickfix::MemoryStoreFactory.new, settings(dir, 'initiator',
	"ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\nTargetCompID=ACC\n" +
	(1..count).map { |i| "[SESSION]\nSenderCompID=INI#{i}\n" }.join), quiet)
acceptor.start
Quickfix._forceNextSpawnFailure if mode == 'fallback'
initiatorThread = initiator.start
wait_for(20) { logged_on(count) == count }
puts "logged_on=#{logged_on(count)}"
# A session is logged on before its onLogon is called, so wait for what the callbacks record: each session's Logon
# fromAdmin and onLogon. Bounded, so a callback that never runs fails the case rather than hanging it.
wait_for(20) { app.threads.size >= 2 * count }

case mode
when 'connections'
	onLogon = drain(app.threads).select { |callback, _| callback == :onLogon }.map(&:last)
	puts "distinct=#{onLogon.uniq.size}"
	puts "names=#{onLogon.map(&:name).uniq.join(',')}"
	puts "spawners=#{threads_named('quickfix spawner').size}"
	initiator.stop
	initiatorThread.join(15)
	puts "left=#{wait_for(20) { threads_named('quickfix callbacks').empty? } ? 0 : threads_named('quickfix callbacks').size}"
	puts "all_ended=#{onLogon.none?(&:alive?)}"
when 'fallback'
	callbacks = drain(app.threads).to_h
	puts "fromadmin_thread=#{callbacks[:fromAdmin]&.name}"
	puts "onlogon_thread=#{callbacks[:onLogon]&.name}"
	initiator.stop
	initiatorThread.join(15)
end

acceptor.stop
puts 'end=true'
