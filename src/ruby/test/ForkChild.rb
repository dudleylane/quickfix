# Run by ForkTestCase in a process of its own: a program that has made a transport forks. The new process has a copy of
# the binding's state, but of its threads only the one that forked (#336, #338); and its copies of the transports share
# their connections and their listener with the program's own (#337). Prints key=value lines.
#   ForkChild.rb MODE PORT
# made        the forked process does nothing, and ends
# own         it makes a threaded acceptor, runs it until a counterparty has logged on, and ends: its exit hook logs the
#             counterparty out
# takeover    the same with the acceptor the program made before it forked, as when a program makes itself a daemon
# handover    the program polls a SocketAcceptor until a counterparty has logged on and forks; the forked process goes
#             on polling it, stops it and ends, and the program does not touch it again
# incallback  the program runs the acceptor, and its onLogon forks a process that makes a call into the engine and ends
# In the others the program runs an acceptor and an initiator, which are logged on to each other when it forks, and then
# checks that they still are, that a message arrives, and that its port takes a connection:
# reactor     SocketAcceptor and SocketInitiator, run with start; the forked process tries to start them too, and ends
# threaded    the same with the threaded transports, which the forked process leaves alone
# poll        the reactors, driven by poll
# collect     as poll, but the forked process lets its copies go and collects, and leaves without the exit hooks
# close       as threaded, but it stops and closes its copies, and leaves without the exit hooks
require 'quickfix_ruby'
require 'socket'
require 'timeout'
$stdout.sync = true

mode, port = ARGV[0], ARGV[1].to_i
PROGRAM = Process.pid

class App < Quickfix::Application
	attr_reader :received, :logouts
	def initialize(&onLogon)
		super()
		@onLogon = onLogon
		@received = @logouts = 0
	end
	def onCreate(sessionID); end
	def onLogon(sessionID); @onLogon&.call; end
	def onLogout(sessionID)
		@logouts += 1
		puts 'forkedLogout=true' if Process.pid != PROGRAM
	end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID); end
	def toApp(message, sessionID); end
	def fromApp(message, sessionID); @received += 1; end
end

def transport(kind, app, connection, sender, target)
	settings = Quickfix::SessionSettings.new
	settings.setFromString("[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n#{connection}\n" \
		"[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\nTargetCompID=#{target}\n")
	kind.new(app, Quickfix::MemoryStoreFactory.new, settings, Quickfix::ScreenLogFactory.new(false, false, false))
end

def acceptor(port, sender, &onLogon)
	transport(Quickfix::ThreadedSocketAcceptor, App.new(&onLogon), "ConnectionType=acceptor\nSocketAcceptPort=#{port}",
		sender, 'TV')
end

def now = Process.clock_gettime(Process::CLOCK_MONOTONIC)

def waitUntil(seconds = 15)
	deadline = now + seconds
	until (result = yield) || now > deadline
		sleep 0.01
	end
	result
end

# Runs the block on a thread of its own, so that this one's stack, which the collector reads and a fork copies, never
# holds a transport.
def apart(&block) = Thread.new(&block).value

# Waits until the forked process pid, which began at started, has ended: its exit status, or hung if it had to be killed
# after 30 s, and whether it took under 8 s, less than any wait of the exit hook's.
def reap(pid, started)
	ended = waitUntil(30) { Process.wait2(pid, Process::WNOHANG) }
	unless ended
		Process.kill(:KILL, pid)
		Process.wait(pid)
		puts 'forked=hung'
		return
	end
	puts "forked=#{ended[1].exitstatus || "signal #{ended[1].termsig}"}"
	puts "quickly=#{now - started < 8}"
end

def frame(sender, kind, number, fields = {})
	message = Quickfix::Message.new
	{ 8 => 'FIX.4.2', 35 => kind, 49 => 'TV', 56 => sender, 34 => number.to_s,
	  52 => Time.now.utc.strftime('%Y%m%d-%H:%M:%S') }
		.each { |tag, value| message.getHeader.setField(Quickfix::StringField.new(tag, value)) }
	fields.each { |tag, value| message.setField(Quickfix::StringField.new(tag, value)) }
	message.toString
end

# Logs on to sender on port, and yields. Then waits for the Logout, which it answers.
def counterparty(port, sender)
	peer = waitUntil do
		TCPSocket.new('127.0.0.1', port)
	rescue Errno::ECONNREFUSED
		nil
	end
	unless peer
		puts 'peer=refused'
		return
	end
	peer.write(frame(sender, 'A', 1, 98 => '0', 108 => '30'))
	read = String.new
	begin
		Timeout.timeout(15) { read << peer.readpartial(4096) until read.include?("\x0135=A\x01") }
		puts 'loggedOn=true'
		yield if block_given?
		Timeout.timeout(15) { read << peer.readpartial(4096) until read.include?("\x0135=5\x01") }
		puts 'loggedOut=true'
		peer.write(frame(sender, '5', 2))
	rescue EOFError, Timeout::Error, SystemCallError => error
		puts "peer=#{error.class}"
	end
	peer.close
end

case mode
when 'made'
	made = acceptor(port, 'MADE')
	started = now
	reap(fork { nil }, started)
	made.close
when 'own', 'takeover'
	onLogon = proc { puts 'onLogon=true' }
	made = acceptor(port, 'MADE', &onLogon)
	sender = mode == 'own' ? 'OWN' : 'MADE'
	started = now
	pid = fork do
		run = mode == 'own' ? acceptor(port, sender, &onLogon) : made
		run.start
		waitUntil { run.isLoggedOn }
	end
	counterparty(port, sender)
	reap(pid, started)
	made.close
when 'handover'
	polled = transport(Quickfix::SocketAcceptor, App.new { puts 'onLogon=true' },
		"ConnectionType=acceptor\nSocketAcceptPort=#{port}", 'MADE', 'TV')
	peer = Thread.new { counterparty(port, 'MADE') }
	waitUntil do
		polled.poll
		polled.isLoggedOn
	end
	started = now
	pid = fork do
		20.times { polled.poll }
		polled.stop
		waitUntil(20) { !polled.poll }
	end
	reap(pid, started)
	peer.join
	puts 'end=true'
	exit!(0) # its own copy is still logged on, and the exit hook would log the counterparty out
when 'incallback'
	forked = Queue.new
	made = acceptor(port, 'MADE') do
		started = now
		pid = fork { puts "sessions=#{Quickfix::Session.numSessions}" }
		reap(pid, started)
		forked << true
	end
	made.start
	counterparty(port, 'MADE') do
		forked.pop
		Thread.new { made.close }
	end
	waitUntil { made.isStopped rescue true }
else
	threaded = %w[threaded close].include?(mode)
	polled = %w[poll collect].include?(mode)
	accepting, connecting = App.new, App.new
	transports = []
	apart do
		transports << transport(threaded ? Quickfix::ThreadedSocketAcceptor : Quickfix::SocketAcceptor, accepting,
			"ConnectionType=acceptor\nSocketAcceptPort=#{port}", 'ACC', 'INI')
		transports << transport(threaded ? Quickfix::ThreadedSocketInitiator : Quickfix::SocketInitiator, connecting,
			"ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\nReconnectInterval=1",
			'INI', 'ACC')
		transports.each(&:start) unless polled
		nil
	end
	# Waits for the block, polling meanwhile if the transports are polled.
	reached = lambda do |seconds, &condition|
		apart do
			waitUntil(seconds) do
				transports.each(&:poll) if polled
				condition.call
			end
		end
	end
	puts "loggedOn=#{reached.call(15) { transports.all?(&:isLoggedOn) }}"
	started = now
	pid = fork do
		case mode
		when 'reactor'
			refused = transports.count do |each|
				Thread.new do
					Thread.current.report_on_exception = false
					each.block
				end.join
				false
			rescue StandardError
				true
			end
			puts "refused=#{refused}"
		when 'collect'
			transports.clear
			5.times { GC.start(full_mark: true, immediate_sweep: true) }
			left = [Quickfix::Acceptor, Quickfix::Initiator].sum { |kind| ObjectSpace.each_object(kind).count }
			puts "copiesLeft=#{left}"
			exit!(0)
		when 'close'
			transports.each(&:stop)
			transports.each(&:close)
			exit!(0)
		end
	end
	reap(pid, started)
	order = Quickfix::Message.new
	order.getHeader.setField(Quickfix::StringField.new(35, 'D'))
	order.setField(Quickfix::StringField.new(11, 'ORDER'))
	Quickfix::Session.sendToTarget(order, Quickfix::SessionID.new('FIX.4.2', 'INI', 'ACC'))
	puts "delivered=#{reached.call(5) { accepting.received == 1 }}"
	puts "logouts=#{accepting.logouts + connecting.logouts}"
	listening = begin
		TCPSocket.new('127.0.0.1', port).close
		true
	rescue SystemCallError
		false
	end
	puts "listening=#{listening}"
	apart { transports.reverse_each(&:close) }
end
puts 'end=true'
