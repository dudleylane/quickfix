# Run by RubyLogFactoryDeleteTestCase in a process of its own. Since #205 the binding keeps each Log a script
# LogFactory creates and hands destroy the create object, but the C++ director behind it was never deleted -- it
# leaked after destroy (#213). The fix gives the Log's Ruby object back the ownership create disowned, on the release
# that drops the keep, so collecting it deletes the director.
#
# The measure is in-use bytes (mallinfo2, read through Fiddle). mallinfo2 returns struct mallinfo2 (10 size_t); on
# x86-64 SysV that 80-byte struct is returned in memory, via a hidden first pointer argument -> declare it as taking
# that buffer and returning it. One App, one settings and one factory for the whole run, so the only thing that can
# grow per cycle is the Log's director. A script LogFactory carries an unexplained per-cycle baseline (about 229 B
# here), the same across its modes, so the test compares each mode against the delegating control rather than an
# absolute bound.
#   heap_distinct   : a new Log per create -> every destroy drops its keep and re-owns it.
#   heap_shared     : one Log per transport, renewed between cycles so it is collectable -> released and re-owned only
#                     after the last destroy (the single director deleted once). A lost re-own leaves one director per
#                     cycle above the control.
#   heap_delegating : forwards to an inner C++ ScreenLogFactory; its Log is never kept or re-owned -> the control: the
#                     per-cycle baseline with no director to delete, and (under ASan) no double free.
require 'quickfix_ruby'
require 'fiddle'
require 'tmpdir'
$stdout.sync = true

LIBC = Fiddle.dlopen(nil)
SZ = Fiddle::SIZEOF_SIZE_T
MALLINFO2 = Fiddle::Function.new(LIBC['mallinfo2'], [Fiddle::TYPE_VOIDP], Fiddle::TYPE_VOIDP)
BUF = Fiddle::Pointer.malloc(10 * SZ)
def in_use
  MALLINFO2.call(BUF)
  BUF[7 * SZ, SZ].unpack1('Q')               # uordblks is the 8th size_t
end

class App < Quickfix::Application
  def onCreate(s); end
  def onLogon(s); end
  def onLogout(s); end
  def toAdmin(m, s); end
  def fromAdmin(m, s); end
  def toApp(m, s); end
  def fromApp(m, s); end
end

class QuietLog < Quickfix::Log
  def clear; end
  def backup; end
  def onIncoming(s); end
  def onOutgoing(s); end
  def onEvent(s); end
end

class DistinctLogFactory < Quickfix::LogFactory
  def create(*args); QuietLog.new; end        # a new Log per create, kept nowhere
  def destroy(log); end
end

class RenewingSharedLogFactory < Quickfix::LogFactory
  def initialize; super; renew; end
  def renew; @log = QuietLog.new; end          # one Log per transport, replaced between cycles
  def create(*args); @log; end
  def destroy(log); end
end

class DelegatingLogFactory < Quickfix::LogFactory
  def initialize; super; @inner = Quickfix::ScreenLogFactory.new(false, false, false); end
  def create(*args); @inner.create(*args); end # a Log the inner C++ factory owns
  def destroy(log); @inner.destroy(log); end
end

DIR = Dir.mktmpdir
PATH = File.join(DIR, 'acc.cfg')
File.write(PATH, "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nConnectionType=acceptor\nSocketAcceptPort=65432\n" +
  "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC1\nTargetCompID=CLI1\n" +
  "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACC2\nTargetCompID=CLI2\n")
MEM = Quickfix::MemoryStoreFactory.new
APP = App.new
SETTINGS = Quickfix::SessionSettings.new(PATH)

mode = ARGV[0]
cycles = (ARGV[1] || '2000').to_i
puts "module=#{$LOADED_FEATURES.grep(/quickfix\.so$/).first}"

factory = case mode
          when 'heap_distinct'   then DistinctLogFactory.new
          when 'heap_shared'     then RenewingSharedLogFactory.new
          when 'heap_delegating' then DelegatingLogFactory.new
          else
            puts "error=unknown mode #{mode}"
            exit!(2)
          end

def run_cycle(factory)
  acc = Quickfix::SocketAcceptor.new(APP, MEM, SETTINGS, factory)
  Quickfix._destroyTransport(acc)              # deterministic teardown -> destroy for each log
  acc = nil
  factory.renew if factory.respond_to?(:renew)
end

50.times { run_cycle(factory) }                # warm the allocator
GC.start
before = in_use
cycles.times { run_cycle(factory) }
GC.start
after = in_use
puts "cycles=#{cycles}"
puts "heap_delta=#{after - before}"
puts "per_cycle=#{((after - before).to_f / cycles).round(1)}"
puts 'survived=true'
$stdout.flush
exit!(0)
