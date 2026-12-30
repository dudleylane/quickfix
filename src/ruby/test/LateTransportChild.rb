# Run by ExitTestCase in a process of its own. At exit Ruby tells its other threads to end, and waits for each. This
# script's thread makes a transport in its ensure then, once it is the last of them. The binding made a thread of its
# own for that transport, which nothing told to end: the process never exited (#334).
#
#   first: it is the script's first transport.
#   second: another was made before, and the threads the binding made for it have ended (#323).
require 'quickfix_ruby'
require_relative 'TestPorts'
$stdout.sync = true

dir, which = ARGV

class App < Quickfix::Application
	attr_reader :created
	def initialize; super; @created = 0; end
	def onCreate(sessionID); @created += 1; end
	def onLogon(sessionID); end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID); end
	def toApp(message, sessionID); end
	def fromApp(message, sessionID); end
end

make = lambda do |app, sender|
	File.write("#{dir}/#{sender}.cfg", "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nConnectionType=acceptor\n" \
		"SocketAcceptPort=#{TestPorts.free_port}\n[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\n" \
		"TargetCompID=TV\n")
	Quickfix::ThreadedSocketAcceptor.new(app, Quickfix::MemoryStoreFactory.new,
		Quickfix::SessionSettings.new("#{dir}/#{sender}.cfg"))
end

kept = []
kept << make.call(App.new, 'EARLY') if which == 'second'
maker = Thread.new do
	sleep
ensure
	# Ruby no longer lists the main thread by then.
	last = -> { Thread.list == [Thread.current] }
	deadline = Time.now + 15
	sleep 0.01 until last.call || Time.now > deadline
	puts "last=#{last.call}"
	app = App.new
	kept << make.call(app, 'LATE')
	puts "created=#{app.created}"
	puts "threads=#{Thread.list.size}"
end
Thread.pass until maker.stop?
