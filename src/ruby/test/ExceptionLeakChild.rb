# Run by ExceptionLeakTestCase in a process of its own: makes COUNT exceptions cross between Ruby and the engine, each
# way, and prints the bytes in use that each left, as way=bytes. Each way is warmed first, and what Ruby can free is
# collected before each reading. The callbacks are called through a SynchronizedApplication, whose C++ methods call the
# application as the engine does.
require 'quickfix_ruby'
require 'fiddle'
$stdout.sync = true

SIZE = Fiddle::SIZEOF_SIZE_T
# struct mallinfo2 is ten size_t, returned in memory: the caller passes the buffer first (RubyLogFactoryDeleteChild.rb).
MALLINFO2 = Fiddle::Function.new(Fiddle.dlopen(nil)['mallinfo2'], [Fiddle::TYPE_VOIDP], Fiddle::TYPE_VOIDP)
BUFFER = Fiddle::Pointer.malloc(10 * SIZE)

# hblkhd, the fifth, is what malloc mapped on its own, and uordblks, the eighth, what is in use of the rest.
def in_use
	3.times { GC.start }
	MALLINFO2.call(BUFFER)
	fields = BUFFER[0, 10 * SIZE].unpack('J10')
	fields[4] + fields[7]
end

# Under AddressSanitizer, whose allocator mallinfo2 does not see, nothing is in use and nothing is measured: a few of
# each, enough to see that they cross.
COUNT = in_use.zero? ? 1_000 : 50_000

def measure(way, type)
	cross = lambda do |count|
		count.times do
			yield
			raise "#{way}: nothing raised"
		rescue type
		end
	end
	cross.call(COUNT / 5)
	before = in_use
	cross.call(COUNT)
	puts format('%s=%.2f', way, (in_use - before).to_f / COUNT)
end

class App < Quickfix::Application
	def onCreate(sessionID); end
	def onLogon(sessionID); end
	def onLogout(sessionID); end
	def toAdmin(message, sessionID); end

	# Refuses every Logon.
	def fromAdmin(message, sessionID)
		raise Quickfix::RejectLogon.new('refused')
	end

	def toApp(message, sessionID)
		raise Quickfix::DoNotSend.new
	end

	# Reads a field the message does not have.
	def fromApp(message, sessionID)
		message.getField(44)
	end
end

message = Quickfix::Message.new
sessionID = Quickfix::SessionID.new('FIX.4.2', 'SENDER', 'TARGET')
app = App.new
engine = Quickfix::SynchronizedApplication.new(app)
parsed = Quickfix::Message.new
text = 'not FIX' * 200
measure('to_ruby', Quickfix::FieldNotFound) { message.getField(44) }
measure('to_ruby_with_text', Quickfix::InvalidMessage) { parsed.setString(text) }
measure('from_from_app', Quickfix::FieldNotFound) { engine.fromApp(message, sessionID) }
measure('from_from_admin', Quickfix::RejectLogon) { engine.fromAdmin(message, sessionID) }
measure('from_to_app', Quickfix::DoNotSend) { engine.toApp(message, sessionID) }
puts 'done=true'
$stdout.flush
exit!(0)
