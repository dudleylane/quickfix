# Run by ReentrantCallbackTestCase in a process of its own. A Ruby callback may
# raise one of the FIX exceptions the engine expects, and the engine receives it
# as its own C++ exception, even when the same callback is already running
# elsewhere -- on another thread, or nested on the same thread. The process keeps
# running, and so does the thread the raising callback ran on.
#
#   concurrent PORT_R PORT_T: a reactor acceptor session (callbacks on the
#     transport's own thread) and a threaded acceptor session (callbacks on its
#     connection's callbacks thread) share one application. A latch holds the two
#     fromAdmin bodies open at once; the threaded session's fromAdmin then raises
#     RejectLogon while the reactor session's is still inside.
#   threaded PORT: the same with two sessions of one threaded acceptor, whose
#     connections' callbacks run on Ruby threads of their own, and so overlap.
#   nested PORT: one threaded acceptor session; toApp of an outer message sends an
#     inner message, so toApp runs again on the same thread and raises DoNotSend at
#     the inner call.
#
# Prints 'survived=true' and 'callback_thread_ok=<bool>' on the way out.
require 'quickfix_ruby'
$stdout.sync = true

$m = Mutex.new
$cv = ConditionVariable.new
$h_inside = false      # the holding session's fromAdmin is running
$t_overlapped = false  # the raising session's fromAdmin raised while the holding one's was inside
$release_h = false     # the holding session's fromAdmin may return
$done = false          # the scenario has played out; later callbacks are no-ops
$h_logon = false       # the holding session reached onLogon
$raiser_thread = nil   # the thread the raising callback ran on
$nested_result = nil   # what the inner toApp send raised

# Wait until the block is true or the deadline passes; $m must be held.
def wait_until(deadline)
  loop do
    return true if yield
    left = deadline - Time.now
    return false if left <= 0
    $cv.wait($m, left)
  end
end

class NoOpApp < Quickfix::Application
  def onCreate(s); end
  def onLogon(s); end
  def onLogout(s); end
  def toAdmin(m, s); end
  def toApp(m, s); end
  def fromApp(m, s); end
  def fromAdmin(m, s); end
end

# The acceptor application for the concurrent and threaded cases: the holding session's fromAdmin stays inside, and
# the raising session's raises while it is.
class OverlapApp < Quickfix::Application
  def initialize(holder, raiser)
    super()
    @holder = holder
    @raiser = raiser
  end
  def onCreate(s); end
  def onLogon(s)
    $m.synchronize do
      $h_logon = true if s.getTargetCompID.getValue == @holder
      $cv.broadcast
    end
  end
  def onLogout(s); end
  def toAdmin(m, s); end
  def toApp(m, s); end
  def fromApp(m, s); end

  def fromAdmin(message, sessionID)
    return unless message.getHeader.getField(35) == 'A'
    case sessionID.getTargetCompID.getValue
    when @holder                      # go inside and stay there
      $m.synchronize do
        return if $done
        $h_inside = true
        $cv.broadcast
        wait_until(Time.now + 10) { $release_h || $done }
        $h_inside = false             # cleared on the way out, so a raising entry that arrives late sees no
      end                             # stale overlap and does not raise at depth 1 (a vacuous pass)
      # returns normally -> this session is accepted
    when @raiser                      # raise while the holding one is inside
      overlapped = false
      $m.synchronize do
        return if $done
        wait_until(Time.now + 10) { $h_inside }
        overlapped = $h_inside
        $t_overlapped = true if overlapped
        $raiser_thread = Thread.current
        $cv.broadcast
      end
      raise Quickfix::RejectLogon.new('refused') if overlapped
    end
  end
end

# The acceptor application for the nested case.
class NestApp < Quickfix::Application
  attr_reader :session
  def onCreate(s); end
  def onLogon(s); $m.synchronize { @session = s; $cv.broadcast }; end
  def onLogout(s); end
  def toAdmin(m, s); end
  def fromAdmin(m, s); end
  def fromApp(m, s); end
  def toApp(message, s)
    head = message.isSetField(148) ? message.getField(148) : '?'
    if head == 'OUTER'
      inner = Quickfix::Message.new
      inner.getHeader.setField(Quickfix::MsgType.new('B'))
      inner.setField(Quickfix::Headline.new('INNER'))
      begin
        Quickfix::Session.sendToTarget(inner, s)   # -> toApp(INNER) on this same thread, re-entered
        r = 'inner returned normally'
      rescue => e
        r = "inner raised #{e.class}"
      end
      $m.synchronize { $nested_result = r; $cv.broadcast }
    elsif head == 'INNER'
      $m.synchronize { $raiser_thread = Thread.current }
      raise Quickfix::DoNotSend.new
    end
  end
end

def settings(dir, name, body)
  File.write("#{dir}/#{name}.cfg",
    "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nReconnectInterval=1\nHeartBtInt=30\n" + body)
  Quickfix::SessionSettings.new("#{dir}/#{name}.cfg")
end

def acc_cfg(port, sender, target)
  "ConnectionType=acceptor\nSocketAcceptPort=#{port}\n" \
  "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\nTargetCompID=#{target}\n"
end

def ini_cfg(port, sender, target)
  "ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\n" \
  "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\nTargetCompID=#{target}\n"
end

# The thread the raising callback ran on survived the raise: it still runs, or it ended normally (status false), as a
# connection's callbacks thread does once its connection has ended, rather than by an exception (status nil).
def callback_thread_ok?
  t = $m.synchronize { $raiser_thread }
  !t.nil? && !t.status.nil?
end

# Waits for the overlap to play out -- the raising session's fromAdmin raised while the holding one's was inside --
# then lets the holding one return, which logs its session on.
def report_overlap
  ok = $m.synchronize { wait_until(Time.now + 20) { $t_overlapped } }
  sleep 0.5                               # let the raise propagate through the engine
  thread_ok = callback_thread_ok?
  $m.synchronize { $release_h = true; $done = true; $cv.broadcast }
  logon = $m.synchronize { wait_until(Time.now + 10) { $h_logon } }
  puts "overlapped=#{ok}"
  puts "holder_logon=#{logon}"
  puts "callback_thread_ok=#{thread_ok}"
  puts 'survived=true'
  $stdout.flush
  exit!(0)
end

dir, mode, *ports = ARGV
mem = Quickfix::MemoryStoreFactory.new

case mode
when 'concurrent'
  rport, tport = ports
  app = OverlapApp.new('CLIR', 'CLIT')
  # reactor acceptor (session ACCR->CLIR): its callbacks run on the transport's own thread
  racc = Quickfix::SocketAcceptor.new(app, mem,
    settings(dir, 'racc', acc_cfg(rport, 'ACCR', 'CLIR')))
  # threaded acceptor (session ACCT->CLIT): its callbacks run on its connection's callbacks thread
  tacc = Quickfix::ThreadedSocketAcceptor.new(app, mem,
    settings(dir, 'tacc', acc_cfg(tport, 'ACCT', 'CLIT')))
  rini = Quickfix::SocketInitiator.new(NoOpApp.new, mem,
    settings(dir, 'rini', ini_cfg(rport, 'CLIR', 'ACCR')))
  tini = Quickfix::SocketInitiator.new(NoOpApp.new, mem,
    settings(dir, 'tini', ini_cfg(tport, 'CLIT', 'ACCT')))
  racc.start; tacc.start; rini.start; tini.start
  puts 'started'
  report_overlap

when 'threaded'
  tport = ports[0]
  app = OverlapApp.new('CLIH', 'CLIT')
  # one threaded acceptor, sessions ACCT->CLIH and ACCT->CLIT: each connection's callbacks run on a thread of its own
  tacc = Quickfix::ThreadedSocketAcceptor.new(app, mem, settings(dir, 'tacc',
    acc_cfg(tport, 'ACCT', 'CLIH') + "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=ACCT\nTargetCompID=CLIT\n"))
  hini = Quickfix::SocketInitiator.new(NoOpApp.new, mem,
    settings(dir, 'hini', ini_cfg(tport, 'CLIH', 'ACCT')))
  tini = Quickfix::SocketInitiator.new(NoOpApp.new, mem,
    settings(dir, 'tini', ini_cfg(tport, 'CLIT', 'ACCT')))
  tacc.start; hini.start; tini.start
  puts 'started'
  report_overlap

when 'nested'
  tport = ports[0]
  app = NestApp.new
  tacc = Quickfix::ThreadedSocketAcceptor.new(app, mem,
    settings(dir, 'tacc', acc_cfg(tport, 'ACCT', 'CLIT')))
  tini = Quickfix::SocketInitiator.new(NoOpApp.new, mem,
    settings(dir, 'tini', ini_cfg(tport, 'CLIT', 'ACCT')))
  tacc.start; tini.start
  puts 'started'
  session = $m.synchronize { wait_until(Time.now + 20) { app.session }; app.session }
  if session
    outer = Quickfix::Message.new
    outer.getHeader.setField(Quickfix::MsgType.new('B'))
    outer.setField(Quickfix::Headline.new('OUTER'))
    sent = Quickfix::Session.sendToTarget(outer, session)
    puts "outer_sent=#{sent}"
  else
    puts 'outer_sent=no-session'
  end
  $m.synchronize { wait_until(Time.now + 10) { $nested_result } }
  thread_ok = callback_thread_ok?
  puts "nested_result=#{$nested_result.inspect}"
  puts "callback_thread_ok=#{thread_ok}"
  puts 'survived=true'
  $stdout.flush
  exit!(0)

else
  warn "unknown mode #{mode.inspect}"
  exit!(2)
end
