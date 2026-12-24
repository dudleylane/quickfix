# What SignalTrapTestCase runs in a process of its own: a trap proc that raises or exits lands, on the main thread,
# at one step of the binding's bookkeeping, at a C method's return, where Ruby 3.3 checks interrupts.
#   SignalTrapChild.rb SITE KIND
# SITE: claim (in _destroyTransport's ensure, at TransportViews.sessionsFreed, after the delete); constructed (in
# KeepsArguments' ensure, at TransportViews.constructed, after a constructor that returned); started (on
# Quickfix._constructionStarted's return, before super); deleted (between KeepsArguments::CONSTRUCTING.delete and
# Quickfix._constructionEnded); dying (on Quickfix._dying's return, before the delete); dangling (at
# TransportViews.endDangling, after a constructor that raised).
# KIND: raise (trap('INT') { raise Interrupt }) or exit (trap('TERM') { exit 3 }).
require 'quickfix_ruby'
$stdout.sync = true
SITE = ARGV[0]
SIGNAL = ARGV[1] == 'exit' ? 'TERM' : 'INT'
if SIGNAL == 'TERM'
	trap('TERM') { exit 3 }
else
	trap('INT') { raise Interrupt }
end
$armed = false

# Sends the signal to this process once armed; Process.kill runs the trap proc before it returns.
def fire
	return unless $armed
	$armed = false
	puts 'signalled=true'
	Process.kill(SIGNAL, Process.pid)
	puts 'continued=true'
end

module After
	def self.hook(name)
		Module.new do
			define_method(name) do |*args|
				result = super(*args)
				fire
				result
			end
		end
	end
end

module Before
	def self.hook(name)
		Module.new do
			define_method(name) do |*args|
				fire
				super(*args)
			end
		end
	end
end

case SITE
when 'claim' then Quickfix::TransportViews.singleton_class.prepend(Before.hook(:sessionsFreed))
when 'constructed' then Quickfix::TransportViews.singleton_class.prepend(Before.hook(:constructed))
when 'started' then Quickfix.singleton_class.prepend(After.hook(:_constructionStarted))
when 'deleted' then Quickfix::KeepsArguments::CONSTRUCTING.singleton_class.prepend(After.hook(:delete))
when 'dying' then Quickfix.singleton_class.prepend(After.hook(:_dying))
when 'dangling' then Quickfix::TransportViews.singleton_class.prepend(Before.hook(:endDangling))
end

# With take, keeps a view of each session it is told of, from onCreate.
class App < Quickfix::Application
	attr_reader :taken

	def initialize(take = false)
		super()
		@take = take
		@taken = []
	end

	def onCreate(sessionID)
		@taken << Quickfix::Session.lookupSession(sessionID) if @take
	end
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
	def onIncoming(text); end
	def onOutgoing(text); end
	def onEvent(text); end
end

# Its first destroy, which a delete makes for its first session's log while the second is still made, looks the
# second up: on the deleting thread, which the delete's own callbacks run on.
class ProbingLogFactory < Quickfix::LogFactory
	attr_accessor :probe
	attr_reader :seen

	def create(*args) = QuietLog.new

	def destroy(log)
		probe, @probe = @probe, nil
		@seen = probe.call if probe
	end
end

def settings(*senders)
	text = "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nConnectionType=acceptor\nSocketAcceptPort=54393\n"
	senders.each { |sender| text += "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\nTargetCompID=T\n" }
	Quickfix::SessionSettings.new.tap { |made| made.setFromString(text) }
end

def sessionID(sender) = Quickfix::SessionID.new('FIX.4.2', sender, 'T')

def attempt
	result = yield
	puts "outcome=#{result.is_a?(Quickfix::Acceptor) ? 'made' : result.inspect}"
rescue Exception => e
	puts "outcome=#{e.class.name}"
end

def live(view)
	address = view && Quickfix._viewAddress(view)
	"#{!address.nil?} #{!address.nil? && Quickfix._liveSessions.include?(address)}"
end

store = Quickfix::MemoryStoreFactory.new
case SITE
when 'claim'
	factory = ProbingLogFactory.new
	acceptor = Quickfix::SocketAcceptor.new(App.new, store, settings('SA', 'SB'), factory)
	sessions = Quickfix._sessionAddresses(acceptor)
	factory.probe = -> { Quickfix::Session.lookupSession(sessionID('SB')) }
	$armed = true
	attempt { Quickfix._destroyTransport(acceptor) }
	puts "seen=#{!factory.seen.nil?} released=#{Quickfix._released(acceptor)}"
	puts "viewLiveSessionLive=#{live(factory.seen)}"
	puts "owned=#{sessions.count { |address| Quickfix::TransportViews::OWNERS[address].equal?(acceptor) }}"
when 'constructed'
	app = App.new(true)
	$armed = true
	attempt { Quickfix::SocketAcceptor.new(app, store, settings('SA', 'SB')) }
	views = app.taken.compact
	puts "views=#{views.size} owned=#{views.count { |view| view.instance_variable_get(:@quickfixOwner) }}"
	4.times do
		GC.start(full_mark: true, immediate_sweep: true)
		sleep 0.02
	end
	puts "viewsLiveSessionsLive=#{views.map { |view| live(view) }.uniq.join(',')}"
	puts "names=#{views.map { |view| view.getSessionID.getSenderCompID.getValue }.join(',')}"
when 'started', 'deleted'
	app = App.new(true)
	$armed = true
	attempt { Quickfix::SocketAcceptor.new(app, store, settings('SA', 'SB')) }
	puts "constructions=#{Quickfix._constructions.inspect} constructing=#{Quickfix::KeepsArguments::CONSTRUCTING.size}"
when 'dying'
	acceptor = Quickfix::SocketAcceptor.new(App.new, store, settings('SA', 'SB'))
	addresses = Quickfix._transportAddresses(acceptor)
	$armed = true
	attempt { Quickfix._destroyTransport(acceptor) }
	elsewhere = Thread.new { Quickfix::Session.lookupSession(sessionID('SB')) ? 'view' : 'nil' }.value
	puts "released=#{Quickfix._released(acceptor)} dying=#{addresses.sum { |address| Quickfix._dyingAt(address) }} " \
		"elsewhere=#{elsewhere}"
	puts "again=#{Quickfix._destroyTransport(acceptor)} " \
		"dyingAfter=#{addresses.sum { |address| Quickfix._dyingAt(address) }}"
when 'dangling'
	holder = Quickfix::SocketAcceptor.new(App.new, store, settings('SB'))
	app = App.new(true)
	$armed = true
	attempt { Quickfix::SocketAcceptor.new(app, store, settings('SA', 'SB')) }
	puts "views=#{app.taken.compact.size} viewLiveSessionLive=#{live(app.taken.compact.first)}"
	puts "constructions=#{Quickfix._constructions.inspect}"
	Quickfix._destroyTransport(holder)
end
puts 'done=true'
