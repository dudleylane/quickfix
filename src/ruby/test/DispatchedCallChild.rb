# Run by DispatchedCallTestCase in a process of its own. A ThreadedSocketAcceptor's callbacks run on a "quickfix
# callbacks" thread while the connection thread that made them waits, holding the engine's locks: a
# SynchronizedApplication's around its callbacks, and the session's around a Log's. An engine call a callback makes
# -- a reply sent from fromApp -- runs on that waiting thread, which can take them again, as in C++; made on the
# callbacks thread, it waited for them, and the process hung (#266). Each mode prints key=value lines, and a hang is
# killed by the parent. The peer is a SocketInitiator, whose callbacks run on its own Ruby thread. crosslog and
# crosswrapper make the call on another session than the callback's, whose connection thread holds the locks meanwhile
# (GHSA-pf7j-4cr3-mqpg).
require 'quickfix_ruby'
require 'socket'
$stdout.sync = true

dir, mode = ARGV

class MyError < StandardError; end

ACCEPTOR = Quickfix::SessionID.new('FIX.4.2', 'ACC', 'INI')
PEER = Quickfix::SessionID.new('FIX.4.2', 'INI', 'ACC')

def order(id)
	message = Quickfix::Message.new
	message.getHeader.setField(Quickfix::StringField.new(35, 'D'))
	message.setField(Quickfix::StringField.new(11, id))
	message
end

def reply(id)
	Quickfix::Session.sendToTarget(order(id), ACCEPTOR)
end

def clOrdID(message)
	message.isSetField(11) ? message.getField(11) : ''
end

# The acceptor's application. Each callback runs the block set for it, if any.
class App < Quickfix::Application
	attr_accessor :on_fromapp, :on_toapp, :on_fromadmin, :on_create
	attr_reader :creates

	def initialize
		super
		@creates = 0
	end

	def onCreate(sessionID); @creates += 1; @on_create&.call(sessionID); end
	def onLogon(sessionID); end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID)
		@on_fromadmin&.call(sessionID.getTargetCompID.getValue, message.getHeader.getField(35))
	end
	def toApp(message, sessionID); @on_toapp&.call(clOrdID(message)); end
	def fromApp(message, sessionID); @on_fromapp&.call(clOrdID(message)); end
end

# The peer's application: records the ClOrdID of each message it receives.
class Peer < Quickfix::Application
	attr_reader :received

	def initialize
		super
		@received = Queue.new
	end

	def onCreate(sessionID); end
	def onLogon(sessionID); end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID); end
	def toApp(message, sessionID); end
	def fromApp(message, sessionID); @received << clOrdID(message); end
end

# A log written in Ruby: the engine calls it holding the session's lock. Each call runs the block set for it, if any.
class HookLog < Quickfix::Log
	def initialize(hooks); super(); @hooks = hooks; end
	def clear; end
	def backup; end
	def onIncoming(s); @hooks[:incoming]&.call(s); end
	def onOutgoing(s); @hooks[:outgoing]&.call(s); end
	def onEvent(s); end
end

class HookLogFactory < Quickfix::LogFactory
	attr_reader :hooks
	def initialize; super; @hooks = {}; @logs = []; end
	def create(*args); log = HookLog.new(@hooks); @logs << log; log; end
	def destroy(log); @logs.delete(log); end
end

def free_port
	TCPServer.open('127.0.0.1', 0) { |s| s.addr[1] }
end

def settings(dir, name, body)
	File.write("#{dir}/#{name}.cfg", "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\n" + body)
	Quickfix::SessionSettings.new("#{dir}/#{name}.cfg")
end

def initiator_body(port, sender, target)
	"ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\nReconnectInterval=1\n" \
		"HeartBtInt=600\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\nTargetCompID=#{target}\n"
end

# What the callbacks report, for the main thread to print in order.
RESULTS = Queue.new

def result
	RESULTS.pop(timeout: 20) || 'timeout'
end

# The ClOrdIDs the peer receives within a second of the last.
def received(peer)
	ids = []
	while (id = peer.received.pop(timeout: 1))
		ids << id
	end
	ids.join(',')
end

app = App.new
peerApp = Peer.new
logs = HookLogFactory.new
quiet = Quickfix::ScreenLogFactory.new(false, false, false)
# reply, nested, exceptions, skips, construct and crosswrapper serve the application through the wrapper, whose mutex
# the connection thread holds around each callback. log, kill, killqueued and crosslog serve it as itself: log and
# crosslog so that only the session's lock is held, killqueued so that a connection's first callback waits for the
# spawner instead of for the wrapper's mutex. killqueued also logs in C++, so that fromAdmin is each connection's first
# callback, and crosswrapper so that only a wrapper's mutex is held.
sync = Quickfix::SynchronizedApplication.new(app)
served = %w[log kill killqueued crosslog].include?(mode) ? app : sync
second = %w[killqueued crosslog].include?(mode)
port = free_port
acceptor = Quickfix::ThreadedSocketAcceptor.new(served, Quickfix::MemoryStoreFactory.new, settings(dir, 'acceptor',
	"ConnectionType=acceptor\nSocketAcceptPort=#{port}\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\n" \
	"TargetCompID=INI\n" + (second ? "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\nTargetCompID=INI2\n" \
		"[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC\nTargetCompID=INI3\n" : '')),
	%w[killqueued crosswrapper].include?(mode) ? quiet : logs)
peer = Quickfix::SocketInitiator.new(peerApp, Quickfix::MemoryStoreFactory.new,
	settings(dir, 'peer', initiator_body(port, 'INI', 'ACC')), quiet)
acceptor.start
peerThread = peer.start
# Both sides: the acceptor is on once it has answered the Logon, the peer once it has read the answer. What the peer
# sends in between is stored, and never sent (#315).
loggedOn = -> { acceptor.isLoggedOn && peer.isLoggedOn }
deadline = Time.now + 20
sleep 0.05 until loggedOn.call || Time.now > deadline
puts "logged_on=#{loggedOn.call}"

case mode
when 'reply'
	# fromApp replies, through the wrapper whose mutex the connection thread holds.
	app.on_fromapp = lambda { |id| RESULTS << "replied=#{reply("re-#{id}")}" }
	Quickfix::Session.sendToTarget(order('R1'), PEER)
	puts result
	puts "received=#{received(peerApp)}"
when 'log'
	# The log's onIncoming, called holding the session's lock, replies on the same session.
	logs.hooks[:incoming] = lambda do |s|
		RESULTS << "replied=#{reply('re-L1')}" if s.include?("\x0111=L1\x01")
	end
	Quickfix::Session.sendToTarget(order('L1'), PEER)
	puts result
	puts "received=#{received(peerApp)}"
when 'nested'
	# fromApp replies; the reply's toApp comes back to the callbacks thread, and so does its onOutgoing, called holding
	# the session's lock, which reads the session's sequence number under that lock: a call made from a callback a
	# handed call made.
	app.on_fromapp = lambda { |id| RESULTS << "replied=#{reply("re-#{id}")}" }
	app.on_toapp = lambda { |id| RESULTS << "toapp=#{id}" if id == 're-N1' }
	logs.hooks[:outgoing] = lambda do |s|
		next unless s.include?("\x0111=re-N1\x01")
		RESULTS << "outgoing_seq=#{Quickfix::Session.lookupSession(ACCEPTOR).getExpectedSenderNum}"
	end
	Quickfix::Session.sendToTarget(order('N1'), PEER)
	puts result
	puts result
	puts result
	puts "received=#{received(peerApp)}"
when 'exceptions'
	# A DoNotSend raised by the reply's toApp drops the reply, and sendToTarget returns false; a SessionNotFound raised
	# by the handed call reaches the callback, which rescues it.
	app.on_toapp = lambda { |id| raise Quickfix::DoNotSend.new if id == 're-X1' }
	app.on_fromapp = lambda do |id|
		if id == 'X3'
			begin
				Quickfix::Session.sendToTarget(order('re-X3'), Quickfix::SessionID.new('FIX.4.2', 'NO', 'ONE'))
				RESULTS << 'x3_rescued=none'
			rescue StandardError => error
				RESULTS << "x3_rescued=#{error.class.name.split('::').last}"
			end
		else
			RESULTS << "#{id.downcase}_replied=#{reply("re-#{id}")}"
		end
	end
	%w[X1 X2 X3].each do |id|
		Quickfix::Session.sendToTarget(order(id), PEER)
		puts result
	end
	puts "received=#{received(peerApp)}"
when 'skips'
	# A reply whose call is skipped (#228) is tried again and sent once; with a raise pending, the raise is delivered
	# and the reply never sent.
	app.on_fromapp = lambda do |id|
		if id == 'S1'
			Quickfix._forceNextGvlSkip
			RESULTS << "s1_replied=#{reply('re-S1')}"
		else
			Quickfix._forceNextGvlSkip { raise MyError }
			begin
				reply('re-S2')
				RESULTS << 's2_raised=none'
			rescue MyError => error
				RESULTS << "s2_raised=#{error.class}"
			end
		end
	end
	%w[S1 S2].each do |id|
		Quickfix::Session.sendToTarget(order(id), PEER)
		puts result
	end
	puts "received=#{received(peerApp)}"
when 'construct'
	# A transport made inside a callback with the same wrapper: its session's onCreate takes the wrapper's mutex. The
	# constructor is handed to the connection thread, and its onCreate comes back to this callbacks thread, which looks
	# up the session it is making there.
	made = []
	app.on_create = lambda { |id| RESULTS << "oncreate_kept=#{!Quickfix::Session.lookupSession(id).nil?}" }
	app.on_fromapp = lambda do |id|
		before = app.creates
		made << Quickfix::SocketInitiator.new(sync, Quickfix::MemoryStoreFactory.new,
			settings(dir, 'made', initiator_body(free_port, 'MADE', 'OTHER')), quiet)
		RESULTS << 'constructed=true'
		RESULTS << "oncreate=#{app.creates - before}"
		RESULTS << "constructions=#{Quickfix._constructions.inspect}"
	end
	Quickfix::Session.sendToTarget(order('C1'), PEER)
	4.times { puts result }
when 'kill'
	# A Thread#kill landing in the reply's toApp, on the connection's callbacks thread while the reply is handed to the
	# connection thread: the reply is sent, no callback runs after it on that thread -- the reply's onOutgoing among
	# them -- and the kill ends the thread once the callback that made the reply has returned (#147).
	entered = Queue.new
	outgoing = 0
	app.on_fromapp = lambda { |id| reply("re-#{id}") }
	app.on_toapp = lambda do |id|
		next unless id == 're-K1'
		$callbackThread = Thread.current
		entered << true
		sleep 5
	end
	logs.hooks[:outgoing] = lambda { |s| outgoing += 1 if s.include?("\x0111=re-K1\x01") }
	Quickfix::Session.sendToTarget(order('K1'), PEER)
	puts "in_callback=#{!entered.pop(timeout: 20).nil?}"
	$callbackThread.kill
	puts "killed=#{!$callbackThread.join(15).nil?}"
	puts "status=#{$callbackThread.status.inspect}"
	puts "outgoing=#{outgoing}"
	puts "received=#{received(peerApp)}"
when 'crosslog', 'crosswrapper'
	# INI's fromApp forwards its order to INI2's session while that session's connection thread waits for a callback
	# of its own: the session's Log's onIncoming, called holding the session's lock, or, on an acceptor with a wrapper
	# of its own, the other application's fromApp, called holding that wrapper's mutex. That callback returns a moment
	# after the forward has begun, which waits for the lock until then. Were one thread to run every connection's
	# callbacks, it could not start before INI's returned: held is false then, and the forward, made after all, never
	# returns.
	app2 = App.new
	peer2App = Peer.new
	port2 = port
	if mode == 'crosswrapper'
		port2 = free_port
		acceptor2 = Quickfix::ThreadedSocketAcceptor.new(Quickfix::SynchronizedApplication.new(app2),
			Quickfix::MemoryStoreFactory.new, settings(dir, 'acceptor2', "ConnectionType=acceptor\n" \
				"SocketAcceptPort=#{port2}\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC2\n" \
				"TargetCompID=INI2\n"), quiet)
		acceptor2.start
	end
	sender2 = acceptor2 ? 'ACC2' : 'ACC'
	other = Quickfix::SessionID.new('FIX.4.2', sender2, 'INI2')
	peer2 = Quickfix::SocketInitiator.new(peer2App, Quickfix::MemoryStoreFactory.new,
		settings(dir, 'peer2', initiator_body(port2, 'INI2', sender2)), quiet)
	peer2Thread = peer2.start
	secondOn = -> { peer2.isLoggedOn && Quickfix::Session.lookupSession(other).isLoggedOn }
	deadline = Time.now + 20
	sleep 0.05 until secondOn.call || Time.now > deadline
	puts "second_logged_on=#{secondOn.call}"
	forwarding = Queue.new
	holding = Queue.new
	begun = Queue.new
	hold = lambda do
		holding << true
		begun.pop(timeout: 10)
		sleep 0.2
	end
	app.on_fromapp = lambda do |id|
		next unless id == 'F1'
		forwarding << true
		RESULTS << "held=#{!holding.pop(timeout: 5).nil?}"
		begun << true
		RESULTS << "forwarded=#{Quickfix::Session.sendToTarget(order('re-F1'), other)}"
	end
	if mode == 'crosslog'
		logs.hooks[:incoming] = lambda { |s| hold.call if s.include?("\x0111=H1\x01") }
	else
		app2.on_fromapp = lambda { |id| hold.call if id == 'H1' }
	end
	Quickfix::Session.sendToTarget(order('F1'), PEER)
	puts "forwarding=#{!forwarding.pop(timeout: 20).nil?}"
	Quickfix::Session.sendToTarget(order('H1'), Quickfix::SessionID.new('FIX.4.2', 'INI2', sender2))
	puts result
	puts result
	puts "received=#{received(peer2App)}"
	peer2.stop
	peer2Thread.join(15)
	acceptor2&.stop
when 'killqueued'
	# The thread that runs a connection's first callback ends while another connection's first callback waits for it:
	# the waiting one is skipped, and its connection thread released, so the acceptor stops. That thread is the spawner,
	# which runs a callback itself when it cannot make the connection a thread of its own, and a kill landing in that
	# callback ends it (#147). Each waiting connection thread is woken on its own (#266), so this one has to be woken by
	# name.
	ran = Queue.new
	entered = Queue.new
	app.on_fromadmin = lambda do |target, type|
		next unless type == 'A'
		ran << target
		next unless target == 'INI2'
		$callbackThread = Thread.current
		entered << true
		sleep 5
	end
	Quickfix._forceNextSpawnFailure
	peer2 = Quickfix::SocketInitiator.new(Peer.new, Quickfix::MemoryStoreFactory.new,
		settings(dir, 'peer2', initiator_body(port, 'INI2', 'ACC')), quiet)
	peer2Thread = peer2.start
	puts "in_callback=#{!entered.pop(timeout: 20).nil?}"
	puts "on_spawner=#{$callbackThread.name == 'quickfix spawner'}"
	# INI3's Logon waits for the spawner, which runs INI2's; a second is ample for its connection thread to read it.
	peer3 = Quickfix::SocketInitiator.new(Peer.new, Quickfix::MemoryStoreFactory.new,
		settings(dir, 'peer3', initiator_body(port, 'INI3', 'ACC')), quiet)
	peer3Thread = peer3.start
	sleep 1
	$callbackThread.kill
	puts "killed=#{!$callbackThread.join(15).nil?}"
	ids = []
	ids << ran.pop until ran.empty?
	puts "ran=#{ids.join(',')}"
	peer2.stop
	peer2Thread.join(15)
	peer3.stop
	peer3Thread.join(15)
end

peer.stop
peerThread.join(15)
acceptor.stop
puts 'end=true'
