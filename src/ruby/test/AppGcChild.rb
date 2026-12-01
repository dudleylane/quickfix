# Run by AppGcTestCase in a process of its own: a transport with a session LOGGED ON, then collected.
# The engine's onLogout, which ~SocketAcceptor runs from the GC for a session still logged on, must reach
# the application, not one freed in the same pass (#204). The binding pins the application while an ACCEPTOR
# session it serves is logged on (RubyApplication, src/ruby/quickfix.i) and releases it when the last logs
# out. An initiator is not pinned -- its destructor calls no onLogout and it can be torn down without one, so
# a pin there would never be released. Prints key=value lines. All but the initiator and started modes drive
# the acceptor with poll() and a raw silent peer.
#   drop_nocycle        the application does not refer to its transport: pinned while logged on, it stays
#                       for the destructor's onLogout, the transport is collected, and it is then released
#   stop_drop_nocycle   drop_nocycle, but stop() first without polling (#204's own repro and #203's deferred
#                       stop state): the session is still logged on at the destructor, which logs it out
#   drop_appcycle       the application refers to its transport: the pin roots the cycle, so the transport
#                       is never collected (a leak in place of the crash) and its session stays registered
#   close_appcycle      drop_appcycle, but close() first: the transport is stopped, freed and unregistered,
#                       the last onLogout releases the pin, and the application is then collectable
#   stop_poll_appcycle  drop_appcycle, but stop() then poll() to false first (#203 drains the logout): the
#                       session logs out, the pin is released, and the transport is collected
#   drop_initiator      a logged-on SocketInitiator (against a kept acceptor peer) dropped: its destructor
#                       calls no onLogout, so it must not be pinned, and its application must be collected
#   start_stop_acceptor a start()ed SocketAcceptor (its own thread, not poll()) with a raw peer logged on,
#                       then stop()ed and dropped: stop() logs out and releases the pin
require 'quickfix_ruby'
require 'socket'
require 'weakref'
$stdout.sync = true
$events = []

class App < Quickfix::Application
  attr_accessor :transport, :tag
  def onCreate(sessionID); end
  def onLogon(sessionID); $events << "#{tag}logon:#{sessionID.toString}"; end
  def onLogout(sessionID); $events << "#{tag}logout:#{sessionID.toString}"; end
  def toAdmin(message, sessionID); end
  def fromAdmin(message, sessionID); end
  def toApp(message, sessionID); end
  def fromApp(message, sessionID); end
end

def acceptorSettings(port, sender = 'GC0', target = 'TV')
  result = Quickfix::SessionSettings.new
  result.setFromString("[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n" \
    "ConnectionType=acceptor\nSocketAcceptPort=#{port}\n" \
    "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\nTargetCompID=#{target}\n")
  result
end

def initiatorSettings(port, sender = 'CL', target = 'SV')
  result = Quickfix::SessionSettings.new
  result.setFromString("[DEFAULT]\nNonStopSession=Y\nUseDataDictionary=N\nHeartBtInt=30\n" \
    "ConnectionType=initiator\nSocketConnectHost=127.0.0.1\nSocketConnectPort=#{port}\nReconnectInterval=1\n" \
    "[SESSION]\nBeginString=FIX.4.2\nSenderCompID=#{sender}\nTargetCompID=#{target}\n")
  result
end

def logonWire(sender, target, seq)
  message = Quickfix::Message.new
  header = message.getHeader
  header.setField(Quickfix::StringField.new(8, 'FIX.4.2'))
  header.setField(Quickfix::StringField.new(35, 'A'))
  header.setField(Quickfix::StringField.new(49, sender))
  header.setField(Quickfix::StringField.new(56, target))
  header.setField(Quickfix::IntField.new(34, seq))
  header.setField(Quickfix::StringField.new(52, Time.now.utc.strftime('%Y%m%d-%H:%M:%S')))
  message.setField(Quickfix::IntField.new(98, 0))
  message.setField(Quickfix::IntField.new(108, 30))
  message.toString
end

def pins
  Quickfix.respond_to?(:_quickfixPinCount) ? Quickfix._quickfixPinCount : 'none'
end

def rawLogon(port, target = 'GC0')
  socket = nil
  30.times do
    begin
      socket = TCPSocket.new('127.0.0.1', port)
      break
    rescue Errno::ECONNREFUSED
      sleep 0.05
      yield if block_given?
    end
  end
  raise 'no listener' unless socket
  socket.write(logonWire('TV', target, 1))
  socket
end

def waitFor(tag)
  deadline = Time.now + 10
  until $events.any? { |event| event.start_with?(tag) } || Time.now > deadline
    yield if block_given?
    sleep 0.01
  end
end

def registered?(sender = 'GC0', target = 'TV')
  !Quickfix::Session.lookupSession(Quickfix::SessionID.new('FIX.4.2', sender, target)).nil?
end

mode = ARGV[0]
port = TCPServer.open('127.0.0.1', 0) { |server| server.addr[1] }
weak = nil
kept = nil

# The non-director modes (#223). A SynchronizedApplication or a NullApplication is handed to the engine as itself, so
# a transport made with one holds that C++ object, and an acceptor's destructor calls onLogout on it for each session
# still logged on. Its delete waits for each transport and wrapper using it, which Quickfix._quickfixApplicationCount
# records: printed as uses_*, it must be back where it started once everything is collected. Each prints logged_on,
# the App's logouts, uses, registered, and whether each Ruby object was collected (*_alive).
#   sync_drop           a SynchronizedApplication around App, its acceptor logged on, dropped (#223's repro)
#   null_drop           a NullApplication, the same
#   sync_null_drop      a SynchronizedApplication around a NullApplication, the same: the wrapper uses the inner one
#   nested_drop         a SynchronizedApplication around a SynchronizedApplication around App, the same
#   sync_unused         a SynchronizedApplication around a NullApplication, made with no transport, dropped
#   pin_twice           sync_drop, the acceptor pinned again first: the use the first pin counted is let go
#   sync_shared         one SynchronizedApplication around App for two acceptors, both logged on: the first closed
#                       while the wrapper is referenced, then the second and the wrapper dropped
#   sync_appcycle_close a SynchronizedApplication around an App that refers to its acceptor, closed, dropped
#   sync_initiator_drop a SocketInitiator made with a SynchronizedApplication around App, logged on to a kept
#                       acceptor, dropped
def uses
  Quickfix.respond_to?(:_quickfixApplicationCount) ? Quickfix._quickfixApplicationCount : 'none'
end

def alive?(ref)
  ref.weakref_alive? ? true : false
rescue WeakRef::RefError
  false
end

def logOn(acceptor, port, target = 'GC0')
  acceptor.poll
  socket = rawLogon(port, target) { acceptor.poll }
  deadline = Time.now + 10
  until acceptor.isLoggedOn || Time.now > deadline
    acceptor.poll
    sleep 0.01
  end
  socket
end

if %w[sync_drop null_drop sync_null_drop nested_drop sync_unused pin_twice sync_shared sync_appcycle_close
      sync_initiator_drop].include?(mode)
  puts "uses_before=#{uses}"
  refs = {}
  loggedOn = 0
  sessions = [%w[GC0 TV]]
  kept = Thread.new do
    app = App.new
    refs['app'] = WeakRef.new(app)
    case mode
    when 'sync_unused'
      inner = Quickfix::NullApplication.new
      wrapper = Quickfix::SynchronizedApplication.new(inner)
      refs['inner'] = WeakRef.new(inner)
      refs['engine'] = WeakRef.new(wrapper)
      puts "uses_held=#{uses}"
      nil
    when 'sync_shared'
      wrapper = Quickfix::SynchronizedApplication.new(app)
      refs['engine'] = WeakRef.new(wrapper)
      port2 = TCPServer.open('127.0.0.1', 0) { |server| server.addr[1] }
      sessions << %w[GC1 TV]
      first = Quickfix::SocketAcceptor.new(wrapper, Quickfix::MemoryStoreFactory.new, acceptorSettings(port))
      second = Quickfix::SocketAcceptor.new(wrapper, Quickfix::MemoryStoreFactory.new, acceptorSettings(port2, 'GC1'))
      sockets = [logOn(first, port), logOn(second, port2, 'GC1')]
      loggedOn = [first, second].count(&:isLoggedOn)
      puts "uses_held=#{uses}"
      first.close
      puts "uses_after_close=#{uses}"
      second.poll
      puts "second_logged_on=#{second.isLoggedOn}"
      sockets
    when 'sync_initiator_drop'
      peerApp = App.new
      peerApp.tag = 'peer'
      $peer = Quickfix::SocketAcceptor.new(peerApp, Quickfix::MemoryStoreFactory.new,
        acceptorSettings(port, 'SV', 'CL'))
      wrapper = Quickfix::SynchronizedApplication.new(app)
      refs['engine'] = WeakRef.new(wrapper)
      sessions = [%w[CL SV]]
      initiator = Quickfix::SocketInitiator.new(wrapper, Quickfix::MemoryStoreFactory.new, initiatorSettings(port))
      deadline = Time.now + 15
      until $events.any? { |event| event.start_with?('logon:FIX.4.2:CL') } || Time.now > deadline
        $peer.poll
        initiator.poll
        sleep 0.01
      end
      loggedOn = initiator.isLoggedOn ? 1 : 0
      puts "uses_held=#{uses}"
      nil
    else
      inner =
        case mode
        when 'null_drop' then nil
        when 'sync_null_drop' then Quickfix::NullApplication.new
        when 'nested_drop' then Quickfix::SynchronizedApplication.new(app)
        else app
        end
      engine = inner ? Quickfix::SynchronizedApplication.new(inner) : Quickfix::NullApplication.new
      refs['inner'] = WeakRef.new(inner) if inner && !inner.equal?(app)
      refs['engine'] = WeakRef.new(engine)
      store = Quickfix::MemoryStoreFactory.new
      acceptor = Quickfix::SocketAcceptor.new(engine, store, acceptorSettings(port))
      app.transport = acceptor if mode == 'sync_appcycle_close'
      if mode == 'pin_twice'
        puts "uses_pinned=#{uses}"
        Quickfix.send(:_quickfixPinAcceptor, acceptor, store, nil)
        puts "uses_repinned=#{uses}"
      end
      socket = logOn(acceptor, port)
      loggedOn = acceptor.isLoggedOn ? 1 : 0
      puts "uses_held=#{uses}"
      acceptor.close if mode == 'sync_appcycle_close'
      socket
    end
  end.value
  puts "logged_on=#{loggedOn}"
  puts "logout_before_gc=#{$events.count { |event| event.start_with?('logout:') }}"
  3.times { GC.start(full_mark: true, immediate_sweep: true) }
  puts 'survived=true'
  puts "logout=#{$events.count { |event| event.start_with?('logout:') }}"
  puts "uses=#{uses}"
  puts "pins=#{pins}"
  puts "registered=#{sessions.any? { |sender, target| registered?(sender, target) }}"
  refs.each { |name, ref| puts "#{name}_alive=#{alive?(ref)}" }
  kept = nil
  puts 'end=true'
  exit
end

case mode
when 'drop_initiator'
  # The acceptor peer is kept alive the whole time, so only the initiator's lifetime is under test. The
  # initiator's application must not be pinned: nothing would ever release it.
  peer_app = App.new
  peer_app.tag = 'peer'
  kept = Quickfix::SocketAcceptor.new(peer_app, Quickfix::MemoryStoreFactory.new, acceptorSettings(port, 'SV', 'CL'))
  Thread.new do
    app = App.new
    initiator = Quickfix::SocketInitiator.new(app, Quickfix::MemoryStoreFactory.new, initiatorSettings(port))
    deadline = Time.now + 15
    until $events.any? { |event| event.start_with?('logon:FIX.4.2:CL') } || Time.now > deadline
      kept.poll
      initiator.poll
      sleep 0.01
    end
    weak = WeakRef.new(app)
    nil
  end.value
  10.times { kept.poll; sleep 0.01 }
  reg_sender, reg_target = 'CL', 'SV'
when 'threaded_forced_stop'
  # A ThreadedSocketAcceptor runs a thread per connection, so it is not collectable while running. A
  # forced stop(true) skips the Logout-message wait, but disconnect() still calls onLogout, which
  # releases the pin; the drop then collects the application.
  Thread.new do
    app = App.new
    acceptor = Quickfix::ThreadedSocketAcceptor.new(app, Quickfix::MemoryStoreFactory.new, acceptorSettings(port))
    acceptor.start
    socket = rawLogon(port)
    waitFor('logon:')
    weak = WeakRef.new(app)
    acceptor.stop(true)
    socket
  end.value
  reg_sender, reg_target = 'GC0', 'TV'
when 'start_stop_acceptor'
  # A start()ed acceptor runs block() on its own thread, so it is not collectable while running; stop()
  # logs its session out, releasing the pin, and the drop then collects it.
  Thread.new do
    app = App.new
    acceptor = Quickfix::SocketAcceptor.new(app, Quickfix::MemoryStoreFactory.new, acceptorSettings(port))
    acceptor.start
    sleep 0.01 while acceptor.isStopped && $events.empty?
    socket = rawLogon(port)
    waitFor('logon:')
    weak = WeakRef.new(app)
    acceptor.stop
    acceptor.instance_variable_get(:@quickfixThread)&.join(20)
    socket
  end.value
  reg_sender, reg_target = 'GC0', 'TV'
else
  # The acceptor poll() modes.
  kept = Thread.new do
    application = App.new
    acceptor = Quickfix::SocketAcceptor.new(application, Quickfix::MemoryStoreFactory.new, acceptorSettings(port))
    application.transport = acceptor unless mode.end_with?('nocycle')
    acceptor.poll
    socket = rawLogon(port) { acceptor.poll }
    waitFor('logon:') { acceptor.poll }
    weak = WeakRef.new(application)
    case mode
    when 'stop_drop_nocycle'
      acceptor.stop
    when 'close_appcycle'
      acceptor.close
    when 'stop_poll_appcycle'
      acceptor.stop
      deadline = Time.now + 15
      loop { break if Time.now > deadline || !acceptor.poll }
    end
    socket
  end.value
  reg_sender, reg_target = 'GC0', 'TV'
end

puts "logon=#{$events.count { |event| event.start_with?('logon:') }}"
# A logout here came from close()/the drain/stop(), not from the collector's destructor.
puts "logout_before_gc=#{$events.count { |event| event.start_with?('logout:') }}"
puts "pins_before_drop=#{pins}"
3.times { GC.start(full_mark: true, immediate_sweep: true) }
puts 'survived=true'
puts "logout=#{$events.count { |event| event.start_with?('logout:') }}"
puts "pins=#{pins}"
puts "registered=#{registered?(reg_sender, reg_target)}"
app_alive =
  begin
    weak.weakref_alive? ? true : false
  rescue WeakRef::RefError
    false
  end
puts "app_alive=#{app_alive}"
kept = nil
puts 'end=true'
