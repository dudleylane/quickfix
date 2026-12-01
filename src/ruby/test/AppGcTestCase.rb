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

  # #223: a SynchronizedApplication or a NullApplication is handed to the engine as itself, so the acceptor holds that
  # C++ object. Dropped with a session logged on, it and the acceptor went in one collection, and one deleted first
  # left the destructor's onLogout using freed memory: master segfaults in each drop below. Its delete now waits for
  # every transport and wrapper using it; uses counts those, and must be back at none once everything is collected.
  def test_a_dropped_synchronized_application_outlives_its_acceptor
    lines = child('sync_drop')
    assert_equal('1', lines['logged_on'], 'the peer should have logged on')
    assert_equal('0', lines['uses_before'], 'nothing is used before the acceptor is made')
    assert_equal('2', lines['uses_held'], 'the acceptor uses the wrapper')
    assert_equal('1', lines['logout'], "the destructor's onLogout should reach the application through the wrapper")
    assert_equal('0', lines['uses'], 'every use should be let go once the acceptor has been deleted')
    assert_equal('false', lines['registered'], 'the acceptor should be collected and its session unregistered')
    assert_equal('false', lines['engine_alive'], 'the wrapper should be collected')
    assert_equal('false', lines['app_alive'], 'the application should be collected')
  end

  def test_a_dropped_null_application_outlives_its_acceptor
    lines = child('null_drop')
    assert_equal('1', lines['logged_on'], 'the peer should have logged on')
    assert_equal('2', lines['uses_held'], 'the acceptor uses the NullApplication')
    assert_equal('0', lines['uses'], 'every use should be let go once the acceptor has been deleted')
    assert_equal('false', lines['registered'], 'the acceptor should be collected and its session unregistered')
    assert_equal('false', lines['engine_alive'], 'the NullApplication should be collected')
  end

  # The wrapper reaches its own application from the acceptor's destructor, so a NullApplication it wraps is used
  # by the wrapper until the wrapper's delete.
  def test_a_null_application_inside_a_dropped_wrapper_outlives_the_acceptor
    lines = child('sync_null_drop')
    assert_equal('1', lines['logged_on'], 'the peer should have logged on')
    assert_equal('3', lines['uses_held'], 'the acceptor uses the wrapper, and the wrapper the NullApplication')
    assert_equal('0', lines['uses'], 'every use should be let go once the acceptor has been deleted')
    assert_equal('false', lines['registered'], 'the acceptor should be collected and its session unregistered')
    assert_equal('false', lines['engine_alive'], 'the wrapper should be collected')
    assert_equal('false', lines['inner_alive'], 'the NullApplication should be collected')
  end

  def test_a_wrapper_inside_a_dropped_wrapper_outlives_the_acceptor
    lines = child('nested_drop')
    assert_equal('1', lines['logged_on'], 'the peer should have logged on')
    assert_equal('3', lines['uses_held'], 'the acceptor uses the outer wrapper, and that the inner one')
    assert_equal('1', lines['logout'], "the destructor's onLogout should reach the application through both wrappers")
    assert_equal('0', lines['uses'], 'every use should be let go once the acceptor has been deleted')
    assert_equal('false', lines['registered'], 'the acceptor should be collected and its session unregistered')
    assert_equal('false', lines['engine_alive'], 'the outer wrapper should be collected')
    assert_equal('false', lines['inner_alive'], 'the inner wrapper should be collected')
    assert_equal('false', lines['app_alive'], 'the application should be collected')
  end

  # A wrapper no transport was made with is deleted by its own free, which lets its application go.
  def test_an_unused_wrapper_lets_its_application_go
    lines = child('sync_unused')
    assert_equal('2', lines['uses_held'], 'the wrapper uses the NullApplication')
    assert_equal('0', lines['uses'], 'the wrapper deleted should let the NullApplication go')
    assert_equal('false', lines['engine_alive'], 'the wrapper should be collected')
    assert_equal('false', lines['inner_alive'], 'the NullApplication should be collected')
  end

  # A transport pinned again counts one use still: the use the first pin counted is let go.
  def test_a_transport_pinned_again_counts_one_use
    lines = child('pin_twice')
    assert_equal('2', lines['uses_pinned'], 'the acceptor uses the wrapper')
    assert_equal('2', lines['uses_repinned'], 'pinned again, the acceptor still uses the wrapper once')
    assert_equal('1', lines['logout'], "the destructor's onLogout should reach the application through the wrapper")
    assert_equal('0', lines['uses'], 'every use should be let go once the acceptor has been deleted')
    assert_equal('false', lines['registered'], 'the acceptor should be collected and its session unregistered')
  end

  # Two acceptors use one wrapper: closing the first lets its use go and leaves the wrapper to the second.
  def test_a_wrapper_two_acceptors_use_outlives_both
    lines = child('sync_shared')
    assert_equal('2', lines['logged_on'], 'both peers should have logged on')
    assert_equal('3', lines['uses_held'], 'each acceptor uses the wrapper')
    assert_equal('2', lines['uses_after_close'], 'the closed acceptor should have let its use go')
    assert_equal('true', lines['second_logged_on'], 'the second acceptor should be unaffected')
    assert_equal('1', lines['logout_before_gc'], 'close() should log its session out')
    assert_equal('2', lines['logout'], "the second's destructor should log its session out through the wrapper")
    assert_equal('0', lines['uses'], 'every use should be let go once both acceptors have been deleted')
    assert_equal('false', lines['registered'], 'both sessions should be unregistered')
    assert_equal('false', lines['engine_alive'], 'the wrapper should be collected')
  end

  # Nothing is rooted for the wrapper: an application that refers to its acceptor, behind a wrapper, is collected
  # with it once close() has logged it out.
  def test_a_cycle_behind_a_wrapper_is_collected_once_closed
    lines = child('sync_appcycle_close')
    assert_equal('1', lines['logged_on'], 'the peer should have logged on')
    assert_equal('1', lines['logout_before_gc'], 'close() should log the session out')
    assert_equal('0', lines['uses'], 'close() should have let the use go')
    assert_equal('false', lines['registered'], 'close() should unregister the session')
    assert_equal('false', lines['engine_alive'], 'the wrapper should be collected')
    assert_equal('false', lines['app_alive'], 'the application should be collected')
  end

  # An initiator's destructor calls no onLogout, but it uses the wrapper the same way until it has been deleted.
  def test_a_wrapper_a_dropped_initiator_uses_is_let_go
    lines = child('sync_initiator_drop')
    assert_equal('1', lines['logged_on'], 'the initiator should have logged on')
    assert_equal('2', lines['uses_held'], 'the initiator uses the wrapper')
    assert_equal('0', lines['logout'], 'an initiator destructor calls no onLogout')
    assert_equal('0', lines['uses'], 'every use should be let go once the initiator has been deleted')
    assert_equal('false', lines['registered'], 'the dropped initiator should be collected and unregistered')
    assert_equal('false', lines['engine_alive'], 'the wrapper should be collected')
    assert_equal('false', lines['app_alive'], 'the application should be collected')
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
