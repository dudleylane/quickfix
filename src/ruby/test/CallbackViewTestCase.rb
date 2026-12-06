require 'rbconfig'
require 'socket'
require 'test/unit'
require 'tmpdir'
require_relative 'ChildLoadPath'

# A callback's Message is a proxy of the engine's own object, reused on the next parse and freed when
# the thread exits; the views taken from it -- its header, trailer, groups, and views of those --
# point into it. Nothing ended one the Ruby code kept past the callback, so it read the next message
# or freed memory (#199). The binding now ties the proxy and its views to the callback and ends them
# when it returns, so each raises ObjectPreviouslyDeleted instead. A view of the script's OWN message,
# which on an outbound send aliases the callback proxy's C++ object but is a different Ruby object, is
# left untouched. Each case runs in a process of its own (CallbackViewChild.rb).
class CallbackViewTestCase < Test::Unit::TestCase

  # A kept group view, a view of a group under it, a header view and the proxy are all ended when the
  # callback returns, and the documented remedy -- a copy kept from the callback -- still reads its
  # data. Run on both transports, which deliver inbound callbacks by different paths.
  def test_inbound_views_are_ended_threaded
    assert_inbound('threaded')
  end

  def test_inbound_views_are_ended_reactor
    assert_inbound('reactor')
  end

  # sendToTarget hands toApp a proxy that aliases the script's own message. The fix must end the
  # proxy, not the own message: the proxy is a different Ruby object, a field set through it reaches
  # the own message, and a view of the own message survives the send -- and a second send of it.
  def test_outbound_aliasing_leaves_the_own_message
    out = run_child('aliasing', 1)
    assert_equal(0, out[:status].exitstatus, out[:report])
    %w[proxy_differs_from_own own_write_through own_view_survived own_has_no_root
       own_view_survived_second_send survived].each do |key|
      assert_match(/^#{key}=true$/, out[:stdout], out[:report])
    end
  end

  # A nested callback's return ends its own proxy and views, not the outer callback's: the outer proxy
  # and view still work after the inner send returns, and are ended only when the outer returns.
  def test_nested_callback_ends_only_its_own
    out = run_child('nested', 1)
    assert_equal(0, out[:status].exitstatus, out[:report])
    %w[logon inner_ended_after_it_returned outer_alive_after_inner outer_ended_after_outer_returned
       survived].each do |key|
      assert_match(/^#{key}=true$/, out[:stdout], out[:report])
    end
  end

  # The proxy and a view kept in toApp are ended even when the callback raises one of the FIX
  # exceptions the engine expects (DoNotSend) -- the end runs on the C++-exception path too.
  def test_views_are_ended_on_a_raise
    out = run_child('raise', 1)
    assert_equal(0, out[:status].exitstatus, out[:report])
    assert_match(/^group_view_ended=true$/, out[:stdout], out[:report])
    assert_match(/^proxy_ended=true$/, out[:stdout], out[:report])
    assert_match(/^survived=true$/, out[:stdout], out[:report])
  end

  # A Thread#kill landing in a callback that kept a view ends the view on the deferred-kill return,
  # before the kill goes on.
  def test_views_are_ended_on_a_deferred_kill
    out = run_child('kill', 1)
    assert_equal(0, out[:status].exitstatus, out[:report])
    assert_match(/^logon=true$/, out[:stdout], out[:report])
    assert_match(/^entered=true$/, out[:stdout], out[:report])
    assert_match(/^callback_thread_ended=true$/, out[:stdout], out[:report])
    assert_match(/^group_view_ended=true$/, out[:stdout], out[:report])
    assert_match(/^proxy_ended=true$/, out[:stdout], out[:report])
    assert_match(/^survived=true$/, out[:stdout], out[:report])
  end

  private

  def assert_inbound(transport)
    out = run_child('inbound', 1, transport)
    assert_equal(0, out[:status].exitstatus, out[:report])
    %w[logon group_view_ended subgroup_view_ended header_view_ended proxy_ended
       copy_data_preserved copy_view_works survived].each do |key|
      assert_match(/^#{key}=true$/, out[:stdout], out[:report])
    end
  end

  def free_ports(n)
    n.times.map { TCPServer.open('127.0.0.1', 0) { |s| s.addr[1] } }
  end

  def run_child(mode, nports, *extra)
    Dir.mktmpdir do |dir|
      child = File.join(__dir__, 'CallbackViewChild.rb')
      out, err = IO.pipe, IO.pipe
      args = [dir, mode, *extra, *free_ports(nports).map(&:to_s)]
      pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby, child, *args, out: out[1], err: err[1])
      out[1].close
      err[1].close
      status = nil
      900.times do
        break if (status = Process.wait2(pid, Process::WNOHANG))
        sleep 0.1
      end
      unless status
        Process.kill('KILL', pid)
        status = Process.wait2(pid)
      end
      stdout, stderr = out[0].read, err[0].read
      report = "mode=#{mode} #{extra.inspect} #{status[1].inspect}\nstdout:\n#{stdout}\nstderr:\n#{stderr}"
      { status: status[1], stdout: stdout, stderr: stderr, report: report }
    end
  end
end
