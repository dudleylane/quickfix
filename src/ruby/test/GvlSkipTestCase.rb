require 'rbconfig'
require 'test/unit'
require 'tmpdir'
require_relative 'ChildLoadPath'

# A Session, Initiator or Acceptor method whose rb_thread_call_without_gvl2 is skipped -- an interrupt already
# pending on the thread -- never runs with the GVL held (#228): the wrapper delivers the interrupt and tries
# the call again without the GVL, converting its arguments afresh. Quickfix._forceNextGvlSkip forces the skip.
# block() and stop() return false to their Ruby retry instead (#219, #220; CloseTestCase). Each child runs in
# a process of its own, and one that hangs is killed: before #228 the first three deadlocked.
class GvlSkipTestCase < Test::Unit::TestCase

	# Session.sendToTarget (its own wrapper) waits for a SynchronizedApplication's mutex that a parked callback
	# holds; it returns once the callback has, and sends the message once.
	def test_send_to_target_skip_does_not_deadlock
		lines, status, output = runChild('send_to_target')
		assert_equal('true', lines['sent'], output)
		assert_equal('1', lines['toapp'], output)
		assert_equal('1', lines['received'], output)
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# Session#disconnect (the generic wrapper) calls onLogout through the same mutex.
	def test_disconnect_skip_does_not_deadlock
		lines, status, output = runChild('disconnect')
		assert_equal('true', lines['disconnected'], output)
		assert_equal('1', lines['onlogout'], output)
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# poll() (its own wrapper) reads a Logon and calls fromAdmin through the same mutex.
	def test_poll_skip_does_not_deadlock
		lines, status, output = runChild('poll')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['polled'], output)
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# A Thread#raise pending at the skip is delivered there, and the call is never made.
	def test_a_raise_pending_at_a_skip_is_delivered_without_the_call
		lines, status, output = runChild('pending_raise')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('nil', lines['result'], output)
		assert_equal('MyError', lines['raised'], output)
		assert_equal('0', lines['toapp'], output)
		assert_equal('0', lines['received'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# Under Thread.handle_interrupt(... => :never) the raise stays pending: the call is made once and returns,
	# and the raise lands on leaving the block.
	def test_a_masked_raise_at_a_skip_lets_the_call_run_once
		lines, status, output = runChild('masked_raise')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['result'], output)
		assert_equal('MyError', lines['raised'], output)
		assert_equal('1', lines['toapp'], output)
		assert_equal('1', lines['received'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# 100 skips in a row are tried through; the 101st raises ThreadError, and the next call runs.
	def test_skips_in_a_row_are_retried_up_to_a_limit
		lines, status, output = runChild('depth')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['after_100'], output)
		assert_equal('ThreadError', lines['after_101'], output)
		assert_equal('true', lines['next'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# A skip whose interrupt raises leaves no skips counted: 100 of them, then 100 skips in a row, and the call runs.
	def test_a_raise_at_a_skip_resets_the_count
		lines, status, output = runChild('raise_resets')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('MyError:100', lines['raised'], output)
		assert_equal('0', lines['toapp'], output)
		assert_equal('true', lines['after_100'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# A skipped lookupSession hands out a view that close still ends.
	def test_a_skipped_lookup_returns_a_view_close_ends
		lines, status, output = runChild('lookup')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('Quickfix::Session', lines['view'], output)
		assert_equal('true', lines['view_logged_on'], output)
		assert_equal('ObjectPreviouslyDeleted', lines['after_close'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# What runs where the interrupt is delivered may end the call's receiver: the retry raises, not uses it.
	def test_a_receiver_ended_at_a_skip_raises
		lines, status, output = runChild('ended_at_skip')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('ObjectPreviouslyDeleted', lines['call'], output)
		assert_equal('ObjectPreviouslyDeleted', lines['closed'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def runChild(mode)
		Dir.mktmpdir do |dir|
			child = File.join(__dir__, 'GvlSkipChild.rb')
			reader, writer = IO.pipe
			pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby, child, dir, mode, out: writer, err: writer)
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
			lines = output.lines.map(&:chomp).select { |line| line.include?('=') }.to_h { |line| line.split('=', 2) }
			[lines, status[1], output]
		end
	end
end
