# Run by ScriptLogFactoryTestCase in a process of its own. The engine holds each Log a LogFactory creates until it
# calls destroy with it; the binding keeps the script's Log alive meanwhile and hands destroy the object create
# returned (#205).
#   drop:  a LogFactory that keeps no reference to the Log it returns. After GC, a message still reaches the log -- on
#          the unfixed binding the collected Log's director is used and the process crashes.
#   match: a LogFactory that keeps each created Log keyed by object_id and drops it in destroy by the same id. After
#          the transport is destroyed it must hold 0 (destroy was handed the create object); unfixed, destroy gets a
#          different proxy, so the delete misses and every log is still held.
# The binding keeps the Logs where no script can reach them (#275). Kept on the factory's own object, as they were, a
# frozen factory made the keep raise, and freezing what the factory held made the release raise; either raise
# unwound the engine's frames from inside a constructor or a destructor, and left this thread's callback count stuck.
#   frozen_factory:   a factory frozen before the transport is made.
#   frozen_reachable: one Log for every create, and everything reachable from the factory frozen once the transport
#                     is made; then close.
#   frozen_collected: the same, the transport dropped, and its delete made by the GC.
require 'quickfix_ruby'
require 'socket'
require 'tmpdir'
$stdout.sync = true
DIR = Dir.mktmpdir

class App < Quickfix::Application
  def onCreate(s); end
  def onLogon(s); end
  def onLogout(s); end
  def toAdmin(m, s); end
  def fromAdmin(m, s); end
  def toApp(m, s); end
  def fromApp(m, s); end
end

# The messages the logs were told of.
INCOMING = Queue.new

class QuietLog < Quickfix::Log
  def clear; end
  def backup; end
  def onIncoming(s); INCOMING << s; end
  def onOutgoing(s); end
  def onEvent(s); end
end

class DroppingLogFactory < Quickfix::LogFactory
  def create(*args); QuietLog.new; end    # keeps nothing
  def destroy(log); end
end

class MatchingLogFactory < Quickfix::LogFactory
  def initialize; super; @held = {}; end
  def create(*args); log = QuietLog.new; @held[log.object_id] = log; log; end
  def destroy(log); @held.delete(log.object_id); end
  def held; @held.size; end
end

# Returns one Log for every create: the binding keeps it keyed by its C++ address with a count, and must release it
# only once destroy has been called that many times.
class SharedLogFactory < Quickfix::LogFactory
  def initialize; super; @log = QuietLog.new; @creates = 0; @destroys = 0; end
  attr_reader :creates
  def create(*args); @creates += 1; @log; end
  def destroy(log); @destroys += 1 if log.equal?(@log); end   # identity: did destroy get the shared log?
  def outstanding; @creates - @destroys; end
end

# Returns one Log, made once, for every create, and writes nothing of its own there: it works frozen.
class FrozenSharedLogFactory < Quickfix::LogFactory
  def initialize; super; @log = QuietLog.new; end
  def create(*args); @log; end
  def destroy(log); end
end

# How many Logs the binding keeps for the factory (none once every log is released).
def binding_held(factory); Quickfix._logsKept(factory); end

# Freezes object and everything reachable from it through instance variables, Arrays and Hashes.
def freeze_reachable(object, seen = {}.compare_by_identity)
  return if seen[object]
  seen[object] = true
  object.instance_variables.each { |name| freeze_reachable(object.instance_variable_get(name), seen) }
  object.each { |item| freeze_reachable(item, seen) } if object.is_a?(Array)
  object.each { |key, value| freeze_reachable(key, seen); freeze_reachable(value, seen) } if object.is_a?(Hash)
  object.freeze
end

def outcome
  yield
  'ok'
rescue Exception => e
  e.class.name
end

def free_port
  s = TCPServer.new('127.0.0.1', 0); p = s.addr[1]; s.close; p
end

def cfg(kind, port, sender, target)
  conn = kind == 'acceptor' ? "ConnectionType=acceptor\nSocketAcceptPort=#{port}\n" :
    "ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\nReconnectInterval=1\n"
  path = File.join(DIR, "#{sender}.cfg")
  File.write(path, "[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n" + conn +
    "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\nTargetCompID=#{target}\n")
  Quickfix::SessionSettings.new(path)
end

def quiet; Quickfix::ScreenLogFactory.new(false, false, false); end

mode = ARGV[0]
puts "module=#{$LOADED_FEATURES.grep(/quickfix\.so$/).first}"
port = free_port
mem = Quickfix::MemoryStoreFactory.new

case mode
when 'drop'
  acc = Quickfix::SocketAcceptor.new(App.new, mem, cfg('acceptor', port, 'ACC', 'CLI'), DroppingLogFactory.new)
  ini = Quickfix::SocketInitiator.new(App.new, mem, cfg('initiator', port, 'CLI', 'ACC'), quiet)
  acc.start; ini.start
  # Both sides: what the initiator sends before it has read the answer to its Logon is stored, and never sent (#315).
  loggedOn = -> { acc.isLoggedOn && ini.isLoggedOn }
  deadline = Time.now + 20
  sleep 0.05 until loggedOn.call || Time.now > deadline
  puts "loggedOn=#{loggedOn.call}"
  5.times { GC.start }                   # frees the dropped logs on the unfixed binding
  INCOMING.clear                         # the Logon
  Quickfix::Session.sendToTarget(Quickfix::Message.new, Quickfix::SessionID.new('FIX.4.2', 'CLI', 'ACC'))
  puts "logged_after_gc=#{!INCOMING.pop(timeout: 20).nil?}"
  puts 'survived=true'
when 'match'
  factory = MatchingLogFactory.new
  acc = Quickfix::SocketAcceptor.new(App.new, mem, cfg('acceptor', port, 'ACC', 'CLI'), factory)
  created = factory.held
  Quickfix._destroyTransport(acc)        # destroys the transport -> destroy for each log
  acc = nil
  2.times { GC.start }
  puts "created=#{created}"
  puts "held_after_destroy=#{factory.held}"    # the script's own dict: destroy got the create object
  puts "binding_held=#{binding_held(factory)}" # the binding's keep map: release actually fired
  puts 'survived=true'
when 'shared'
  factory = SharedLogFactory.new
  acc = Quickfix::SocketAcceptor.new(App.new, mem, cfg('acceptor', port, 'ACC', 'CLI'), factory)
  creates = factory.creates
  Quickfix._destroyTransport(acc)
  acc = nil
  2.times { GC.start }
  puts "creates=#{creates}"                    # >= 2 (transport log + session log), all the same object
  puts "outstanding=#{factory.outstanding}"    # create - destroy (by identity); 0 means destroy got the shared log
  puts "binding_held=#{binding_held(factory)}" # the count-per-address keep released after the last destroy
  puts 'survived=true'
when 'frozen_factory'
  factory = DroppingLogFactory.new.freeze
  acc = nil
  puts "made=#{outcome { acc = Quickfix::SocketAcceptor.new(App.new, mem, cfg('acceptor', port, 'ACC', 'CLI'), factory) }}"
  puts "in_callback=#{Quickfix._inCallback}"
  puts "binding_held=#{binding_held(factory)}"                   # the transport's Log and its session's
  puts "closed=#{outcome { acc.close }}"
  puts "binding_held_after_close=#{binding_held(factory)}"
  puts 'survived=true'
when 'frozen_reachable'
  factory = FrozenSharedLogFactory.new
  acc = Quickfix::SocketAcceptor.new(App.new, mem, cfg('acceptor', port, 'ACC', 'CLI'), factory)
  puts "binding_held=#{binding_held(factory)}"                   # one Log, for the transport and its session
  freeze_reachable(factory)
  puts "closed=#{outcome { acc.close }}"
  puts "in_callback=#{Quickfix._inCallback}"
  puts "binding_held_after_close=#{binding_held(factory)}"
  puts 'survived=true'
when 'frozen_collected'
  factory = FrozenSharedLogFactory.new
  # Made and dropped on a thread of its own, whose stack is gone once it has ended: the GC scans a live thread's
  # stack conservatively, and a stale reference left there would keep the transport alive.
  Thread.new do
    Quickfix::SocketAcceptor.new(App.new, mem, cfg('acceptor', port, 'ACC', 'CLI'), factory)
    freeze_reachable(factory)
    nil
  end.join
  puts "collected=#{outcome { 5.times { GC.start(full_mark: true, immediate_sweep: true) } }}"
  puts "registered=#{!Quickfix::Session.lookupSession(Quickfix::SessionID.new('FIX.4.2', 'ACC', 'CLI')).nil?}"
  puts "in_callback=#{Quickfix._inCallback}"
  puts "binding_held_after_collect=#{binding_held(factory)}"
  puts 'survived=true'
end
$stdout.flush
exit!(0)
