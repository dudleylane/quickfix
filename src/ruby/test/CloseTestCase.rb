require 'rbconfig'
require 'socket'
require 'test/unit'
require 'tmpdir'
require_relative 'ChildLoadPath'

# #close ends a transport deterministically (#207): a script whose factory or application refers to its
# transport -- which the #201 pin keeps alive, and its sessions registered -- can close it rather than wait
# for the GC or the at_exit hook. close stops it and deletes it; afterward a second transport for the same
# SessionID constructs, a second close is a no-op, and the proxy raises. It refuses a call from a callback or
# the transport's own thread, which would delete it under its own stack. Each child runs in a process of its
# own, so a transport left running cannot take the suite down with it.
class CloseTestCase < Test::Unit::TestCase

	def test_close_unregisters_a_reactor_acceptors_session
		lines, status, output = runChild('reactor')
		assert_equal('Quickfix::ConfigError', lines['second_before_close'], output)
		assert_equal('constructed', lines['second_after_close'], output)
		assert_equal('nil', lines['second_close'], output)
		assert_equal('ObjectPreviouslyDeleted', lines['method_after_close'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_unregisters_a_threaded_acceptors_session
		lines, status, output = runChild('threaded')
		assert_equal('Quickfix::ConfigError', lines['second_before_close'], output)
		assert_equal('constructed', lines['second_after_close'], output)
		assert_equal('nil', lines['second_close'], output)
		assert_equal('ObjectPreviouslyDeleted', lines['method_after_close'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_from_a_reactor_callback_raises
		lines, status, output = runChild('callback_reactor')
		assert_match(/\AThreadError:/, lines['callback'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_from_a_threaded_callback_raises
		lines, status, output = runChild('callback_threaded')
		assert_match(/\AThreadError:/, lines['callback'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_unregisters_a_logged_on_acceptor
		lines, status, output = runChild('logged_on')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('constructed', lines['second_after_close'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_while_another_thread_is_in_block
		lines, status, output = runChild('while_block')
		assert_equal('closed', lines['while_block_close'], output)
		assert_equal('true', lines['blocker_done'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_from_a_sendtotarget_toApp_raises
		lines, status, output = runChild('sendtotarget')
		assert_equal('ThreadError', lines['callback_close'], output)      # the GVL-held in-callback guard
		assert_equal('returned', lines['sendtotarget'], output)           # sendToTarget did not run on freed memory
		assert_equal('closed', lines['close_from_main'], output)          # still closable from outside the callback
		assert_equal('0', lines['pins'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_after_a_raising_toApp_succeeds
		lines, status, output = runChild('donotsend')
		# The in-callback guard decremented as DoNotSend unwound through it, so close() from the main
		# thread afterward does not see a callback still in progress: it succeeds rather than raise.
		assert_equal('closed', lines['close_from_main'], output)
		assert_equal('0', lines['pins'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_from_onLogout_does_not_deadlock
		lines, status, output = runChild('logout_close')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('ThreadError', lines['logout_close'], output)        # the callback's close refused at once
		assert_equal('closed', lines['main_close'], output)               # not "timed out": no #111 deadlock
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_an_initiator
		lines, status, output = runChild('initiator')
		assert_equal('ObjectPreviouslyDeleted', lines['method_after_close'], output)
		assert_equal('0', lines['pins'], output)                          # the #201 pin returned to baseline
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_reports_a_still_running_transport
		lines, status, output = runChild('running')
		assert_match(/\ARuntimeError:/, lines['running'], output)         # raised rather than freed under block()
		assert_equal('closed', lines['cleaned'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_a_refused_delete_leaves_the_transport_as_it_was
		lines, status, output = runChild('refused')
		assert_equal('true', lines['running'], output)                    # pinned: block() left it running
		assert_equal('false', lines['refused'], output)
		assert_equal('true', lines['owned'], output)
		assert_equal('0', lines['dying'], output)
		assert_equal('closed', lines['closed'], output)
		assert_equal('ObjectPreviouslyDeleted', lines['view_after_close'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_reports_a_failed_start
		lines, status, output = runChild('failed_start')
		assert_match(/Error\z/, lines['failed_start'], output)            # the bind failure, re-raised by close
		assert_equal('ObjectPreviouslyDeleted', lines['method_after_close'], output)  # deleted despite it (#123)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# An exception of Ruby's own ended start's thread, not one of FIX's (#386).
	def test_close_deletes_a_transport_whose_start_the_script_ended
		lines, status, output = runChild('raised_into_start')
		assert_equal('IOError', lines['start_ended_with'], output)
		assert_equal('IOError', lines['close'], output)
		assert_equal('ObjectPreviouslyDeleted', lines['method_after_close'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_the_exit_hook_deletes_a_transport_whose_start_the_script_ended
		lines, status, output = runChild('raised_into_start_at_exit')
		assert_equal('true', lines['deleted_by_the_hook'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_a_timeout_ends_a_close_that_waits
		lines, status, output = runChild('timeout_in_close')
		assert_equal('Timeout::Error', lines['close'], output)
		assert_equal('true', lines['at_once'], output)
		assert_equal('closed', lines['second_close'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_start_returns_when_a_close_deletes_its_transport
		lines, status, output = runChild('closed_during_start')
		assert_equal('Thread', lines['acceptor_start'], output)
		assert_equal('Thread', lines['initiator_start'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_does_not_free_a_transport_inside_a_poll_delivered_callback
		lines, status, output = runChild('poll_race')
		# poll() is registered while it runs, so close() from another thread reported the transport still
		# running rather than free it under the parked poll()-delivered callback (#214); it closed cleanly
		# once the callback returned and the poll loop stopped. Under ASan a free-under-poll would abort here.
		assert_equal('RuntimeError', lines['first_close'], output)
		assert_equal('true', lines['poller_joined'], output)   # the conformant loop exited after stop(), not timed out
		assert_equal('closed', lines['second_close'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_does_not_free_an_initiator_inside_a_poll_delivered_callback
		lines, status, output = runChild('poll_race_initiator')
		# The Initiator::poll registration and the _initiatorBlocking predicate: close() refused to free the
		# initiator under its parked poll()-delivered toAdmin, then closed once the poll stopped (#214).
		assert_equal('RuntimeError', lines['first_close'], output)
		assert_equal('true', lines['poller_joined'], output)
		assert_equal('closed', lines['second_close'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_an_unparked_poll_driven_acceptor_from_another_thread
		lines, status, output = runChild('poll_unparked')
		# The ordinary `while acc.poll` loop with a peer logged on, closed from another thread: on master this
		# UAFs mid-pass; fixed, close() never frees under a running poll(), so it succeeds and the loop ends --
		# either cleanly or with ObjectPreviouslyDeleted on the next poll(), never a corrupt read (#214).
		assert_equal('closed', lines['close_unparked'], output)
		assert_equal('true', lines['poller_joined'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_a_poll_that_raises_unregisters_so_close_succeeds
		lines, status, output = runChild('poll_throw')
		# A poll() that raises (its bind fails) unwinds through the registration guard, which unregisters on the
		# C++ exception path too (not only Thread#kill), so close() afterward succeeds rather than report the
		# transport forever running (#214).
		assert_equal('false', lines['blocking_after_throw'], output)
		assert_equal('closed', lines['close_after_throw'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_exit_does_not_free_a_transport_inside_a_poll_delivered_callback
		lines, status, output = runChild('poll_race_exit')
		# The at_exit hook shares _closeTransport, so a poll() in flight keeps it from freeing the transport
		# under the poll thread (#214). Under ASan a free-under-poll would abort the child.
		assert_equal('true', lines['exiting_with_poll_active'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_kill_a_poller_in_a_callback_unregisters_so_close_succeeds
		lines, status, output = runChild('poll_kill')
		# Thread#kill of a poller parked in a poll()-delivered callback unwinds through the registration guard,
		# which unregisters (#147), so the transport is no longer reported blocking and close() succeeds rather
		# than report it forever running and leave it to the finalizer (#214).
		assert_equal('false', lines['blocking_after_kill'], output)
		assert_equal('closed', lines['close_after_kill'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# #220: a stop()/close() whose rb_thread_call_without_gvl2 is skipped (an interrupt already pending) must
	# not run GVL-held -- on a threaded transport that deadlocks the join against the callbacks threads.
	# _forceNextGvlSkip forces the otherwise-unforceable skip; the operation must return (a full regression
	# hangs and the parent kills on timeout). The stop tests are the deterministic guard: isStopped is true
	# only if stop actually ran, and a build without the retry leaves it false. The close tests only confirm
	# close() completes; a build without the retry fails them through status.success? instead -- an unstopped
	# transport that close then frees crashed in a plain run (cause not established) -- so they guard less.
	def test_stop_skip_does_not_deadlock_a_threaded_acceptor
		lines, status, output = runChild('stop_skip_acc')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('stopped', lines['operation'], output)
		assert_equal('true', lines['stopped'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_stop_skip_does_not_deadlock_a_threaded_initiator
		lines, status, output = runChild('stop_skip_ini')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('stopped', lines['operation'], output)
		assert_equal('true', lines['stopped'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_skip_does_not_deadlock_a_threaded_acceptor
		lines, status, output = runChild('close_skip_acc')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('closed', lines['operation'], output)   # close completed; status.success? below also catches a crash
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_skip_does_not_deadlock_a_threaded_initiator
		lines, status, output = runChild('close_skip_ini')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('closed', lines['operation'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_stop_skip_returns_on_a_reactor_acceptor
		lines, status, output = runChild('stop_skip_reactor')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('stopped', lines['operation'], output)  # reactor skip was a bounded stall; the fix returns
		assert_equal('true', lines['stopped'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_during_a_restarts_drain_cancels_the_start
		lines, status, output = runChild('start_drain_close')
		# close()'s stop() during the drain start's block() runs first cancels the start (#222), so block() returns and
		# close() deletes a stopped transport. Before, that stop() was lost: close() raised and the transport ran on.
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['parked'], output)
		assert_equal('closed', lines['close'], output)
		assert_equal('returned', lines['start'], output)
		assert_equal('true', lines['closer_joined'], output)
		assert_equal('true', lines['starter_joined'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def test_close_during_an_initiators_restart_drain_cancels_the_start
		lines, status, output = runChild('initiator_start_drain_close')
		# The same for an initiator (#221): close()'s stop() during the drain start's block() runs first cancels the
		# start, so block() returns and close() deletes a stopped transport.
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['parked'], output)
		assert_equal('closed', lines['close'], output)
		assert_equal('returned', lines['start'], output)
		assert_equal('true', lines['closer_joined'], output)
		assert_equal('true', lines['starter_joined'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def runChild(mode)
		Dir.mktmpdir do |dir|
			child = File.join(__dir__, 'CloseChild.rb')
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
