# Run by SynchronizedApplicationTestCase in a process of its own: an application
# wrapped in a SynchronizedApplication with no other reference to it, then
# collected, then called through the wrapper. The wrapper keeps the application
# (#208), so the calls reach it and the process survives; before, the collected
# application was used from freed memory and the process crashed. A crash is a
# failure in the parent.
#   collected:           the wrapper made as a script makes one (the default).
#   frozen_before_super: a subclass's initialize hands the wrapper out and freezes
#                        it before super, so keeping the application raises. It
#                        raises before the C++ object is made (#275), so a call
#                        through the wrapper raises; before, the object was made
#                        first and the call reached the collected application.
require 'quickfix_ruby'
$stdout.sync = true

class App < Quickfix::Application
	def onCreate(sessionID); end
	def onLogon(sessionID); end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); end
	def fromAdmin(message, sessionID); end
	def toApp(message, sessionID); end
	def fromApp(message, sessionID); end
end

class HandingSynchronizedApplication < Quickfix::SynchronizedApplication
	def initialize(application)
		$handed = self
		freeze
		super
	end
end

# In a method, so no reference to the application is left on the stack the GC scans.
def make_handing
	HandingSynchronizedApplication.new(App.new)
	'ok'
rescue Exception => e
	e.class.name
end

sessionID = Quickfix::SessionID.new('FIX.4.2', 'SENDER', 'TARGET')
case ARGV[0] || 'collected'
when 'collected'
	# The only reference to the application is the one the wrapper keeps.
	sync = Quickfix::SynchronizedApplication.new(App.new)
	5.times { GC.start }
	message = Quickfix::Message.new
	1000.times do
		sync.onLogon(sessionID)
		sync.fromApp(message, sessionID)
	end
when 'frozen_before_super'
	puts "made=#{make_handing}"
	5.times { GC.start }
	called = begin
		$handed.onCreate(sessionID)
		'ok'
	rescue Exception => e
		e.class.name
	end
	puts "called=#{called}"
end
puts 'end=true'
$stdout.flush
