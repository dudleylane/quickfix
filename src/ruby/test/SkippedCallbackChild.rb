# Run by SkippedCallbackTestCase in a process of its own. A callback the binding cannot run must not count as one that
# returned (#323). Each mode prints key=value lines; a hang is killed by the parent.
#
#   spawner: the program ends "quickfix spawner", which makes the thread for each connection's callbacks. A second
#     session then tries to log on, and later an acceptor is made. Then it ends the next spawner, and polls an acceptor.
#   worker: it ends the acceptor connection's "quickfix callbacks" thread, and the counterparty sends an order.
#   resend: the same, and the counterparty asks for an order again.
#   logon: it ends the spawner of a threaded initiator, whose toAdmin adds a password to its Logons, and the session
#     then has to connect again.
#   answering: it ends the acceptor connection's callbacks thread while toAdmin runs on it for the answer to the Logon.
#   stopping: it ends the thread that runs a reactor acceptor's block(), in an order's fromApp: first with the next
#     order read, and then with nothing more to read.
require 'quickfix_ruby'
require 'socket'
require 'timeout'
require_relative 'TestPorts'
include TestPorts
$stdout.sync = true

dir, mode = ARGV

ACCEPTOR = Quickfix::SessionID.new('FIX.4.2', 'ACC', 'INI')
PEER = Quickfix::SessionID.new('FIX.4.2', 'INI', 'ACC')
QUIET = Quickfix::ScreenLogFactory.new(false, false, false)

# Records the Logons and Logouts fromAdmin is asked about, the orders toApp and fromApp are, and each onLogon.
class App < Quickfix::Application
	attr_reader :logons, :logouts, :offered, :received, :told
	attr_accessor :on_toadmin, :on_fromapp

	def initialize
		super
		@logons = Queue.new
		@logouts = Queue.new
		@told = Queue.new
		@offered = Queue.new
		@received = Queue.new
	end

	def onCreate(sessionID); end
	def onLogon(sessionID); @told << true; end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); @on_toadmin&.call(message); end
	def fromAdmin(message, sessionID)
		type = message.getHeader.getField(35)
		@logouts << true if type == '5'
		return unless type == 'A'
		@logons << [sessionID.getTargetCompID.getValue, message.isSetField(58) ? message.getField(58) : 'no password']
	end
	def toApp(message, sessionID); @offered << name(message); end
	def fromApp(message, sessionID)
		@received << name(message)
		@on_fromapp&.call(message.getField(11))
	end

	# An order by its ClOrdID, and whether it is one sent again.
	def name(message)
		message.getField(11) + (message.getHeader.isSetField(43) ? ' again' : '')
	end
end

def settings(dir, name, body)
	File.write("#{dir}/#{name}.cfg", "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nReconnectInterval=1\n" \
		"HeartBtInt=600\nBeginString=FIX.4.2\n" + body)
	Quickfix::SessionSettings.new("#{dir}/#{name}.cfg")
end

def make_acceptor(kind, dir, app, name, port, targets)
	kind.new(app, Quickfix::MemoryStoreFactory.new, settings(dir, name, "ConnectionType=acceptor\n" \
		"SocketAcceptPort=#{port}\nSenderCompID=#{name}\n" + targets.map { |id| "[SESSION]\nTargetCompID=#{id}\n" }.join),
		QUIET)
end

def make_initiator(kind, dir, app, name, port, target)
	kind.new(app, Quickfix::MemoryStoreFactory.new, settings(dir, name, "ConnectionType=initiator\n" \
		"SocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\n[SESSION]\nSenderCompID=#{name}\n" \
		"TargetCompID=#{target}\n"), QUIET)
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

def order(id)
	message = Quickfix::Message.new
	message.getHeader.setField(Quickfix::StringField.new(35, 'D'))
	message.setField(Quickfix::StringField.new(11, id))
	message
end

# Sends the first Logon of sender's session to ACC on port, and says whether it was answered. A socket, since any
# transport this process made or ran for it would start another spawner.
def logged_on_by_hand(port, sender)
	logon = Quickfix::Message.new
	{ 8 => 'FIX.4.2', 35 => 'A', 49 => sender, 56 => 'ACC', 34 => '1', 52 => Time.now.utc.strftime('%Y%m%d-%H:%M:%S') }
		.each { |tag, value| logon.getHeader.setField(Quickfix::StringField.new(tag, value)) }
	{ 98 => '0', 108 => '600' }.each { |tag, value| logon.setField(Quickfix::StringField.new(tag, value)) }
	socket = TCPSocket.new('127.0.0.1', port)
	socket.write(logon.toString)
	read = String.new
	Timeout.timeout(10) { read << socket.readpartial(4096) until read.include?("\x0135=A\x01") }
	true
rescue EOFError, SystemCallError
	false
ensure
	socket&.close
end

def thread_named(name)
	Thread.list.find { |each| each.name == name }
end

def end_thread(name)
	thread = thread_named(name)
	thread.kill
	thread.join(15)
end

app = App.new
peerApp = App.new
port = free_port
threaded = %w[spawner worker resend answering].include?(mode)
acceptor = make_acceptor(threaded ? Quickfix::ThreadedSocketAcceptor : Quickfix::SocketAcceptor, dir, app, 'ACC',
	port, %w[INI INI2])
peer = make_initiator(mode == 'logon' ? Quickfix::ThreadedSocketInitiator : Quickfix::SocketInitiator, dir, peerApp,
	'INI', port, 'ACC')
peerApp.on_toadmin = lambda do |message|
	message.setField(Quickfix::StringField.new(58, 'secret')) if message.getHeader.getField(35) == 'A'
end
entered = Queue.new
if mode == 'answering'
	app.on_toadmin = lambda do |_|
		app.on_toadmin = nil
		entered << Thread.current
		sleep 5
	end
end
threaded ? acceptor.start : (runner = Thread.new { acceptor.block })
peerThread = peer.start
if mode == 'answering'
	answering = entered.pop(timeout: 20)
	answering.kill
	answering.join(15)
end
# Both sides: what is sent before the peer has read the answer to its Logon is stored, and never sent (#315).
logged_on = -> { acceptor.isLoggedOn && peer.isLoggedOn }
puts "logged_on=#{wait_for(20, &logged_on)}"
others = []

case mode
when 'spawner'
	end_thread('quickfix spawner')
	drain(app.logons)
	puts "second_logged_on=#{3.times.map { logged_on_by_hand(port, 'INI2') }.join(',')}"
	puts "second_asked=#{drain(app.logons).map(&:first).join(',')}"
	Quickfix::Session.sendToTarget(order('S1'), PEER)
	wait_for(5) { !app.received.empty? }
	puts "received=#{drain(app.received).join(',')}"
	port3 = free_port
	acceptor3 = make_acceptor(Quickfix::ThreadedSocketAcceptor, dir, App.new, 'ACC3', port3, %w[INI3])
	acceptor3.start
	peer3 = make_initiator(Quickfix::SocketInitiator, dir, App.new, 'INI3', port3, 'ACC3')
	others << [peer3, peer3.start]
	puts "third_logged_on=#{wait_for(10) { peer3.isLoggedOn }}"
	puts "second_logged_on_later=#{logged_on_by_hand(port, 'INI2')}"
	puts "second_asked_later=#{drain(app.logons).map(&:first).join(',')}"
	polled = make_acceptor(Quickfix::ThreadedSocketAcceptor, dir, App.new, 'ACC4', free_port, %w[INI4])
	end_thread('quickfix spawner')
	polled.poll
	puts "spawner_after_a_poll=#{!thread_named('quickfix spawner').nil?}"
	polled.stop
when 'worker'
	end_thread('quickfix callbacks')
	Quickfix::Session.sendToTarget(order('W1'), PEER)
	wait_for(10) { !app.received.empty? }
	sleep 0.5 # for a second one
	puts "received=#{drain(app.received).join(',')}"
when 'resend'
	Quickfix::Session.sendToTarget(order('O1'), ACCEPTOR)
	wait_for(10) { !peerApp.received.empty? }
	end_thread('quickfix callbacks')
	# The Logon took number 1, and the order 2. The counterparty's session would not hand on an order that it has
	# already, so it is made to expect this one once more.
	Quickfix::Session.lookupSession(PEER).setNextTargetMsgSeqNum(2)
	request = Quickfix::Message.new
	request.getHeader.setField(Quickfix::StringField.new(35, '2'))
	request.setField(Quickfix::StringField.new(7, '2'))
	request.setField(Quickfix::StringField.new(16, '2'))
	Quickfix::Session.sendToTarget(request, PEER)
	wait_for(10) { peerApp.received.size > 1 }
	sleep 0.5 # for a third one
	puts "received=#{drain(peerApp.received).join(',')}"
	puts "offered=#{drain(app.offered).join(',')}"
when 'logon'
	end_thread('quickfix spawner')
	Quickfix::Session.lookupSession(ACCEPTOR).disconnect
	wait_for(2.5) { app.logons.size > 1 }
	puts "logons=#{drain(app.logons).map(&:last).join(',')}"
when 'answering'
	puts "told=#{wait_for(5) { !app.told.empty? } ? app.told.size : 0}"
	puts "logons=#{app.logons.size}"
when 'stopping'
	# P0's fromApp holds the reactor until the next two orders are there to be read at once.
	sent = Queue.new
	app.on_fromapp = lambda do |id|
		sent.pop(timeout: 10) if id == 'P0'
		if %w[P1 P3].include?(id)
			entered << true
			sleep 5
		end
	end
	%w[P0 P1 P2].each { |id| Quickfix::Session.sendToTarget(order(id), PEER) }
	sleep 0.5
	sent << true
	entered.pop(timeout: 10)
	runner.kill
	runner.join(15)
	puts "received=#{drain(app.received).join(',')}"
	runner = Thread.new { acceptor.block }
	wait_for(10) { !app.received.empty? }
	puts "received_later=#{drain(app.received).join(',')}"
	# Stopped with nothing more to read, it still answers a Logout, though neither fromAdmin nor toAdmin is called.
	wait_for(10, &logged_on)
	Quickfix::Session.sendToTarget(order('P3'), PEER)
	entered.pop(timeout: 10)
	drain(peerApp.logouts)
	runner.kill
	peer.stop
	puts "logout_answered=#{!peerApp.logouts.empty?}"
	runner.join(15)
end

others.each do |initiator, thread|
	initiator.stop
	thread.join(15)
end
peer.stop
peerThread.join(15)
acceptor3&.stop
acceptor.stop
runner&.join(15)
puts 'end=true'
