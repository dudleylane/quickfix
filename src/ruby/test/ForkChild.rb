# Run by ForkTestCase in a process of its own: a program that has made a transport forks (#336, #338). The new process
# has a copy of the binding's state, but of its threads only the one that forked. Prints key=value lines.
#   ForkChild.rb MODE PORT
# made        the forked process does nothing, and ends
# own         it makes a threaded acceptor, runs it until a counterparty has logged on, and ends: its exit hook logs the
#             counterparty out
# takeover    the same with the acceptor the program made before it forked, as when a program makes itself a daemon
# incallback  the program runs the acceptor, and its onLogon forks a process that makes a call into the engine
require 'quickfix_ruby'
require 'socket'
require 'timeout'
$stdout.sync = true

mode, port = ARGV[0], ARGV[1].to_i

class App < Quickfix::Application
	def initialize(&onLogon)
		super()
		@onLogon = onLogon
	end
	def onCreate(sessionID); end
	def onLogon(sessionID); @onLogon&.call; end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID); end
	def toApp(message, sessionID); end
	def fromApp(message, sessionID); end
end

def acceptor(port, sender, &onLogon)
	settings = Quickfix::SessionSettings.new
	settings.setFromString("[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nConnectionType=acceptor\n" \
		"SocketAcceptPort=#{port}\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\nTargetCompID=TV\n")
	Quickfix::ThreadedSocketAcceptor.new(App.new(&onLogon), Quickfix::MemoryStoreFactory.new, settings,
		Quickfix::ScreenLogFactory.new(false, false, false))
end

def now = Process.clock_gettime(Process::CLOCK_MONOTONIC)

def waitUntil(seconds = 15)
	deadline = now + seconds
	until (result = yield) || now > deadline
		sleep 0.01
	end
	result
end

# Waits until the forked process pid, which began at started, has ended: its exit status, or hung if it had to be killed
# after 30 s, and whether it took under 8 s.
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
when 'incallback'
	forked = Queue.new
	made = acceptor(port, 'MADE') do
		started = now
		pid = fork do
			puts "sessions=#{Quickfix::Session.numSessions}"
			exit!(0)
		end
		reap(pid, started)
		forked << true
	end
	made.start
	counterparty(port, 'MADE') do
		forked.pop
		Thread.new { made.close }
	end
	waitUntil { made.isStopped rescue true }
end
puts 'end=true'
