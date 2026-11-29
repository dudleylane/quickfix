require 'rbconfig'
require 'test/unit'
require_relative 'ChildLoadPath'

# A poll()-driven SocketAcceptor with a session logged on, then collected: the engine's onLogout, which
# ~SocketAcceptor runs from the GC for a session still logged on, must reach the application, not one freed
# in the same pass (#204). The binding pins the application while an acceptor session it serves is logged on
# and releases it when the last logs out; an initiator is never pinned. Each case runs AppGcChild.rb in a
# process of its own, so a crash -- which is what this was before the pin -- is a failure here. On master the
# three acceptor drop cases segfault in free_FIX_SocketAcceptor -> withGvl.
class AppGcTestCase < Test::Unit::TestCase

  # The application does not refer to its transport: pinned while logged on, it survives for the
  # destructor's onLogout, the transport is collected, its session unregistered, and the pin released so
  # the application is collected too.
  def test_an_application_dropped_while_logged_on_survives_the_destructor_logout
    lines = child('drop_nocycle')
    assert_equal('1', lines['logon'], 'the peer should have logged on')
    assert_equal('0', lines['logout_before_gc'], 'nothing logs out before the collection: the destructor does')
    assert_equal('1', lines['logout'], 'the destructor should log the session out on the live application')
    assert_equal('false', lines['registered'], 'the transport should be collected and its session unregistered')
    assert_equal('false', lines['app_alive'], 'the pin should be released once logged out, so the application is collected')
  end

  # #204's own repro: stop() on the poll() path defers the drain (#203) and nothing polls after, so the
  # session is still logged on at the destructor. The pin holds the application for its onLogout.
  def test_an_application_stopped_without_draining_then_dropped_survives
    lines = child('stop_drop_nocycle')
    assert_equal('1', lines['logon'], 'the peer should have logged on')
    assert_equal('0', lines['logout_before_gc'], 'the deferred stop drains nothing without a poll: the destructor logs out')
    assert_equal('1', lines['logout'], 'the destructor should log the session out on the live application')
    assert_equal('false', lines['registered'], 'the transport should be collected and its session unregistered')
    assert_equal('false', lines['app_alive'], 'the pin should be released once logged out, so the application is collected')
  end

  # The cost of the pin, the same class #201 accepts for a factory that refers to its transport: an
  # application that refers to its transport keeps it while logged on, so the cycle is never collected and
  # the session stays registered -- a leak in place of the crash. The process still exits cleanly.
  def test_an_application_that_refers_to_its_transport_keeps_it_while_logged_on
    lines = child('drop_appcycle')
    assert_equal('1', lines['logon'], 'the peer should have logged on')
    assert_equal('0', lines['logout_before_gc'], 'nothing logs out: the peer is silent and no stop/close runs')
    assert_equal('0', lines['logout'], 'the transport is never collected, so the destructor never logs out')
    assert_equal('true', lines['registered'], 'the pinned application roots the transport, so its session stays registered')
    assert_equal('true', lines['app_alive'], 'the application is kept while a session is logged on')
  end

  # close() releases the leak: it stops and frees the transport, which logs the session out and unregisters
  # it, and the last onLogout releases the pin, so the application is collected.
  def test_close_releases_an_application_that_refers_to_its_transport
    lines = child('close_appcycle')
    assert_equal('1', lines['logon'], 'the peer should have logged on')
    assert_equal('1', lines['logout_before_gc'], 'close() should log out before any collection')
    assert_equal('1', lines['logout'], 'close() should log the session out')
    assert_equal('false', lines['registered'], 'close() should free the transport and unregister its session')
    assert_equal('false', lines['app_alive'], 'the released pin should let the application be collected')
  end

  # stop() then poll() to false releases it the other way: the deferred logout drain (#203) logs the session
  # out, releasing the pin, and the transport is then collected.
  def test_stop_then_polling_to_false_releases_the_application
    lines = child('stop_poll_appcycle')
    assert_equal('1', lines['logon'], 'the peer should have logged on')
    assert_equal('1', lines['logout_before_gc'], 'the drain should log out before the collection, not the collector')
    assert_equal('1', lines['logout'], 'the drain should log the session out')
    assert_equal('false', lines['registered'], 'the transport should then be collected and its session unregistered')
    assert_equal('false', lines['app_alive'], 'the released pin should let the application be collected')
  end

  # An initiator's destructor calls no onLogout, and a logged-on one can be dropped without any onLogout,
  # so it must not be pinned -- a pin there would never be released. Its application is collected.
  def test_a_logged_on_initiator_is_not_pinned_and_is_collected
    lines = child('drop_initiator')
    assert_equal('1', lines['logon'], 'the initiator should have logged on')
    assert_equal('0', lines['logout'], 'an initiator destructor calls no onLogout')
    assert_equal('false', lines['registered'], 'the dropped initiator should be collected and unregistered')
    assert_equal('false', lines['app_alive'], 'an initiator is not pinned, so its application is collected')
  end

  # A start()ed acceptor is not collectable while running; stop() logs its session out, releasing the pin,
  # and the drop then collects the application.
  def test_a_started_acceptor_releases_its_application_on_stop
    lines = child('start_stop_acceptor')
    assert_equal('1', lines['logon'], 'the peer should have logged on')
    assert_equal('1', lines['logout_before_gc'], 'stop() should log the session out before any collection')
    assert_equal('false', lines['registered'], 'the stopped and dropped acceptor should be collected and unregistered')
    assert_equal('false', lines['app_alive'], 'stop() releases the pin, so the application is collected')
  end

  # A threaded acceptor is not collectable while running; a forced stop(true) still disconnects, which
  # calls onLogout and releases the pin, so the dropped application is collected.
  def test_a_threaded_acceptor_forced_stop_releases_its_application
    lines = child('threaded_forced_stop')
    assert_equal('1', lines['logon'], 'the peer should have logged on')
    assert_equal('1', lines['logout_before_gc'], 'a forced stop still disconnects and logs the session out')
    assert_equal('false', lines['registered'], 'the stopped and dropped acceptor should be collected and unregistered')
    assert_equal('false', lines['app_alive'], 'the released pin should let the application be collected')
  end

  def child(mode)
    reader, writer = IO.pipe
    pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby, File.join(__dir__, 'AppGcChild.rb'), mode,
      out: writer, err: writer)
    writer.close
    status = nil
    600.times do
      break if (status = Process.wait2(pid, Process::WNOHANG))
      sleep 0.1
    end
    unless status
      Process.kill('KILL', pid)
      status = Process.wait2(pid)
    end
    output = reader.read
    reader.close
    assert(status[1].success?, "exit status #{status[1].inspect}\n#{output}")
    assert_no_match(/Sanitizer/, output)
    lines = output.lines.map(&:chomp).select { |line| line.include?('=') }.to_h { |line| line.split('=', 2) }
    assert_equal('true', lines['survived'], output)
    assert_equal('true', lines['end'], output)
    lines
  end
end
