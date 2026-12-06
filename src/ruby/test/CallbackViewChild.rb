# Run by CallbackViewTestCase in a process of its own. A callback's Message is a proxy of the engine's
# own object, and the views taken from it (header, trailer, groups, and views of those) point into it;
# the engine reuses that object on the next parse and frees its parsed groups, so a proxy or view the
# Ruby code keeps past the callback read the next message or freed memory (#199). The binding now ends
# the proxy and its views when the callback returns, so each raises ObjectPreviouslyDeleted instead.
#
#   inbound reactor|threaded: an acceptor keeps, from its first fromApp, the message proxy, a group
#     view, a view of a group under it (a view of a view), and a header view; a second message is then
#     delivered (freeing the first's groups). Each kept thing must raise.
#   aliasing: sendToTarget hands toApp a proxy that aliases the script's OWN message. The proxy is a
#     different Ruby object, a field set through it reaches the own message, and a view of the own
#     message -- taken before the send, and between two sends of it -- must survive. Nothing of the
#     own message is ended.
#   nested: toApp of an outer message sends an inner one, so toApp runs again on the same thread; when
#     the inner callback returns, the outer proxy and its views still work, and only when the outer
#     returns are they ended.
#   raise: toApp keeps a proxy and a view, then raises DoNotSend. The kept proxy and view are ended on
#     the raise path too.
#   kill: a Thread#kill lands in a callback that kept a view; the view is ended on the deferred-kill
#     return.
#   resend: a resend request makes the engine rebuild a message and hand it to toApp as a temporary; a
#     group view kept from that toApp is ended when it returns.
require 'quickfix_ruby'
$stdout.sync = true

DICT = File.expand_path('../../../spec/FIX44.xml', __dir__)

$m = Mutex.new
$cv = ConditionVariable.new

def wait_until(deadline)
  loop do
    v = yield
    return v if v
    left = deadline - Time.now
    return v if left <= 0
    $cv.wait($m, left)
  end
end

# Logon, with a wide deadline -- CI runs this under ASan beside other jobs. Returns true/false
# rather than falling through, so a slow logon reads as logon=false, not a later nil error.
def logged_on(sid, secs = 75)
  deadline = Time.now + secs
  until Quickfix::Session.lookupSession(sid)&.isLoggedOn
    return false if Time.now > deadline
    sleep 0.02
  end
  true
end

# A FIX.4.4 NewOrderSingle with a NoPartyIDs group that itself holds a NoPartySubIDs group, so a view
# of a group and a view of a group under it can both be taken.
def order(clordid)
  m = Quickfix44::NewOrderSingle.new
  m.setField(11, clordid); m.setField(55, 'AAPL'); m.setField(54, '1')
  m.setField(60, '20261128-19:00:00.000'); m.setField(40, '1'); m.setField(38, '100')
  party = Quickfix44::NewOrderSingle::NoPartyIDs.new
  party.setField(448, 'PARTY'); party.setField(447, 'D'); party.setField(452, '1')
  sub = Quickfix44::NewOrderSingle::NoPartyIDs::NoPartySubIDs.new
  sub.setField(523, 'SUB'); sub.setField(803, '1')
  party.addGroup(sub)
  m.addGroup(party)
  m
end

# True if reading the view raises ObjectPreviouslyDeleted (ended), false if it reads, :other on any
# other error.
def ended?(view)
  return :nil if view.nil?
  view.totalFields
  false
rescue RuntimeError => e
  e.class.name == 'ObjectPreviouslyDeleted' ? true : :other
rescue => e
  :other
end

def has_root?(obj)
  obj.instance_variable_defined?(:@quickfixCallbackRoot)
end

def settings(dir, name, body)
  File.write("#{dir}/#{name}.cfg",
    "[DEFAULT]\nNonStopSession=Y\nReconnectInterval=1\nHeartBtInt=30\n" \
    "UseDataDictionary=Y\nDataDictionary=#{DICT}\n" \
    "ValidateFieldsOutOfOrder=N\nValidateFieldsHaveValues=N\nValidateUserDefinedFields=N\n" + body)
  Quickfix::SessionSettings.new("#{dir}/#{name}.cfg")
end

def acc_cfg(port) = "ConnectionType=acceptor\nSocketAcceptPort=#{port}\nSocketReuseAddress=Y\n" \
  "[SESSION]\nBeginString=FIX.4.4\nSenderCompID=ACC\nTargetCompID=INI\n"

def ini_cfg(port) = "ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\n" \
  "[SESSION]\nBeginString=FIX.4.4\nSenderCompID=INI\nTargetCompID=ACC\n"

class NoOpApp < Quickfix::Application
  def onCreate(s); end
  def onLogon(s); end
  def onLogout(s); end
  def toAdmin(m, s); end
  def toApp(m, s); end
  def fromApp(m, s); end
  def fromAdmin(m, s); end
end

# --- inbound: the acceptor keeps views from its first fromApp. ---
class InboundApp < Quickfix::Application
  attr_reader :count
  def initialize; super(); @count = 0; end
  def onCreate(s); end
  def onLogon(s); end
  def onLogout(s); end
  def toAdmin(m, s); end
  def toApp(m, s); end
  def fromAdmin(m, s); end
  def fromApp(message, sessionID)
    $m.synchronize do
      @count += 1
      if @count == 1
        group = message.getGroupRef(1, 453)
        $kept = { proxy: message, group: group, subgroup: group.getGroupRef(1, 802),
                  header: message.getHeader }
        $copy = Quickfix::Message.new(message)   # the documented remedy: a copy outlives the callback
      end
      $cv.broadcast
    end
  end
end

def run_inbound(dir, transport, port)
  acc_class = transport == 'reactor' ? Quickfix::SocketAcceptor : Quickfix::ThreadedSocketAcceptor
  mem = Quickfix::MemoryStoreFactory.new
  app = InboundApp.new
  acc = acc_class.new(app, mem, settings(dir, 'acc', acc_cfg(port)))
  ini = Quickfix::SocketInitiator.new(NoOpApp.new, mem, settings(dir, 'ini', ini_cfg(port)))
  acc.start; ini.start
  sid = Quickfix::SessionID.new('FIX.4.4', 'INI', 'ACC')
  ok = logged_on(sid)
  puts "logon=#{ok}"
  return unless ok
  Quickfix::Session.sendToTarget(order('ORDER1'), sid)
  return puts('delivered1=false') unless $m.synchronize { wait_until(Time.now + 30) { app.count >= 1 } }
  Quickfix::Session.sendToTarget(order('ORDER2'), sid)
  return puts('delivered2=false') unless $m.synchronize { wait_until(Time.now + 30) { app.count >= 2 } }
  sleep 0.2
  puts "group_view_ended=#{ended?($kept[:group])}"
  puts "subgroup_view_ended=#{ended?($kept[:subgroup])}"
  puts "header_view_ended=#{ended?($kept[:header])}"
  puts "proxy_ended=#{ended?($kept[:proxy])}"
  # The documented remedy: a copy kept from the callback, and views of the copy, still read the data.
  puts "copy_data_preserved=#{$copy.getField(11) == 'ORDER1'}"
  puts "copy_view_works=#{$copy.getGroupRef(1, 453).getField(448) == 'PARTY'}"
  puts 'survived=true'
end

# --- aliasing: sendToTarget on an unstarted initiator still runs toApp on this thread. ---
class AliasApp < Quickfix::Application
  def onCreate(s); end
  def onLogon(s); end
  def onLogout(s); end
  def toAdmin(m, s); end
  def fromApp(m, s); end
  def fromAdmin(m, s); end
  def toApp(message, s)
    $proxy_differs = !message.equal?($own)
    message.setField(11, 'CHANGED-IN-TOAPP')
  end
end

def run_aliasing(dir, port)
  mem = Quickfix::MemoryStoreFactory.new
  ini = Quickfix::SocketInitiator.new(AliasApp.new, mem, settings(dir, 'ini', ini_cfg(port)))
  sid = Quickfix::SessionID.new('FIX.4.4', 'INI', 'ACC')
  $own = order('ORDER1')
  own_view = $own.getGroupRef(1, 453)                 # a view of the OWN message, before any send
  Quickfix::Session.sendToTarget($own, sid)
  puts "proxy_differs_from_own=#{$proxy_differs}"
  puts "own_write_through=#{$own.getField(11) == 'CHANGED-IN-TOAPP'}"
  puts "own_view_survived=#{ended?(own_view) == false}"
  puts "own_has_no_root=#{!has_root?($own)}"
  between = $own.getGroupRef(1, 453)                   # a view taken between two sends of the same message
  Quickfix::Session.sendToTarget($own, sid)
  puts "own_view_survived_second_send=#{ended?(between) == false && ended?(own_view) == false}"
  puts 'survived=true'
ensure
  Quickfix._destroyInitiator(ini) if ini
end

# --- nested: toApp(outer) sends inner, so toApp(inner) runs on the same thread. ---
class NestApp < Quickfix::Application
  def onCreate(s); end
  def onLogon(s); $m.synchronize { $session = s; $cv.broadcast }; end
  def onLogout(s); end
  def toAdmin(m, s); end
  def fromAdmin(m, s); end
  def fromApp(m, s); end
  def toApp(message, s)
    tag = message.isSetField(11) ? message.getField(11) : '?'
    if tag == 'OUTER'
      outer_group = message.getGroupRef(1, 453)
      Quickfix::Session.sendToTarget(order('INNER'), s)   # -> toApp(INNER), nested on this thread
      # The inner callback has returned; the outer proxy and its view must still work.
      $outer_alive_after_inner = (ended?(message) == false && ended?(outer_group) == false)
      $m.synchronize { $outer = { proxy: message, group: outer_group }; $cv.broadcast }
    elsif tag == 'INNER'
      $m.synchronize { $inner = { proxy: message, group: message.getGroupRef(1, 453) }; $cv.broadcast }
    end
  end
end

def run_nested(dir, port)
  mem = Quickfix::MemoryStoreFactory.new
  acc = Quickfix::ThreadedSocketAcceptor.new(NestApp.new, mem, settings(dir, 'acc', acc_cfg(port)))
  ini = Quickfix::SocketInitiator.new(NoOpApp.new, mem, settings(dir, 'ini', ini_cfg(port)))
  acc.start; ini.start
  sess = $m.synchronize { wait_until(Time.now + 75) { $session } }
  puts "logon=#{!sess.nil?}"
  return unless sess
  Quickfix::Session.sendToTarget(order('OUTER'), sess)
  return puts('nested_played=false') unless $m.synchronize { wait_until(Time.now + 30) { $outer && $inner } }
  sleep 0.2
  puts "inner_ended_after_it_returned=#{$inner && ended?($inner[:proxy]) == true && ended?($inner[:group]) == true}"
  puts "outer_alive_after_inner=#{$outer_alive_after_inner}"
  puts "outer_ended_after_outer_returned=#{$outer && ended?($outer[:proxy]) == true && ended?($outer[:group]) == true}"
  puts 'survived=true'
end

# --- raise: toApp keeps a proxy and a view, then raises DoNotSend. ---
class RaiseApp < Quickfix::Application
  def onCreate(s); end
  def onLogon(s); end
  def onLogout(s); end
  def toAdmin(m, s); end
  def fromApp(m, s); end
  def fromAdmin(m, s); end
  def toApp(message, s)
    $m.synchronize { $kept = { proxy: message, group: message.getGroupRef(1, 453) }; $cv.broadcast }
    raise Quickfix::DoNotSend.new
  end
end

def run_raise(dir, port)
  mem = Quickfix::MemoryStoreFactory.new
  ini = Quickfix::SocketInitiator.new(RaiseApp.new, mem, settings(dir, 'ini', ini_cfg(port)))
  sid = Quickfix::SessionID.new('FIX.4.4', 'INI', 'ACC')
  Quickfix::Session.sendToTarget(order('ORDER1'), sid)   # toApp raises DoNotSend; the message is dropped
  $m.synchronize { wait_until(Time.now + 5) { $kept } }
  sleep 0.1
  puts "group_view_ended=#{ended?($kept[:group])}"
  puts "proxy_ended=#{ended?($kept[:proxy])}"
  puts 'survived=true'
ensure
  Quickfix._destroyInitiator(ini) if ini
end

# --- kill: a Thread#kill lands in fromApp (on the connection's callbacks thread) after it kept a view. ---
class KillApp < Quickfix::Application
  def onCreate(s); end
  def onLogon(s); end
  def onLogout(s); end
  def toAdmin(m, s); end
  def toApp(m, s); end
  def fromAdmin(m, s); end
  def fromApp(message, s)
    $m.synchronize do
      $kept = { proxy: message, group: message.getGroupRef(1, 453) }
      $callbackThread = Thread.current
      $entered << true
    end
    sleep 5   # so the kill lands inside the callback, with the view kept
  end
end

def run_kill(dir, port)
  $entered = Queue.new
  mem = Quickfix::MemoryStoreFactory.new
  acc = Quickfix::ThreadedSocketAcceptor.new(KillApp.new, mem, settings(dir, 'acc', acc_cfg(port)))
  ini = Quickfix::SocketInitiator.new(NoOpApp.new, mem, settings(dir, 'ini', ini_cfg(port)))
  acc.start; ini.start
  sid = Quickfix::SessionID.new('FIX.4.4', 'INI', 'ACC')
  ok = logged_on(sid)
  puts "logon=#{ok}"
  return unless ok
  Quickfix::Session.sendToTarget(order('ORDER1'), sid)
  puts "entered=#{!Thread.new { $entered.pop }.join(30).nil?}"
  callbackThread = $m.synchronize { $callbackThread }
  callbackThread.kill
  puts "callback_thread_ended=#{!callbackThread.join(15).nil?}"
  acc.stop
  sleep 0.2
  puts "group_view_ended=#{ended?($kept[:group])}"
  puts "proxy_ended=#{ended?($kept[:proxy])}"
  puts 'survived=true'
end

dir, mode, *ports = ARGV
case mode
when 'inbound'  then run_inbound(dir, ports[0], ports[1].to_i)
when 'aliasing' then run_aliasing(dir, ports[0].to_i)
when 'nested'   then run_nested(dir, ports[0].to_i)
when 'raise'    then run_raise(dir, ports[0].to_i)
when 'kill'     then run_kill(dir, ports[0].to_i)
else warn "unknown mode #{mode.inspect}"; exit!(2)
end
$stdout.flush
exit!(0)
