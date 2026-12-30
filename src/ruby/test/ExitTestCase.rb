require 'rbconfig'
require 'test/unit'
require 'tmpdir'
require_relative 'ChildLoadPath'
require_relative 'TestPorts'

# A Ruby program that ends with an initiator or acceptor alive used to crash at
# exit: Ruby frees every object in no particular order, and one freed after its
# store factory, log factory or application used them from its destructor
# (#105). The program runs in a child process, so its exit status can be seen.
class ExitTestCase < Test::Unit::TestCase

	def test_exit_with_transports_alive
		checkTransports('socket')
	end

	def test_exit_with_transports_alive_threaded
		checkTransports('threaded')
	end

	# A transport whose start failed is deleted at exit too (#123).
	def test_exit_after_a_failed_start
		output = checkTransports('socket', 'StartFailureChild.rb')
		assert_match(/^startFailed=Quickfix::RuntimeError$/, output)
	end

	def test_exit_after_a_failed_start_threaded
		output = checkTransports('threaded', 'StartFailureChild.rb')
		assert_match(/^startFailed=Quickfix::RuntimeError$/, output)
	end

	# A callback still running when the script ends -- parked under start()'s
	# block(), a script's block() or poll(), or an initiator's start() -- leaves the
	# at_exit hook only waiting. The transport is deleted once Ruby has ended the
	# callback's thread, with its factories and application still alive (#224). Each
	# case waits out the hook, so all but poll shorten its wait; poll keeps the
	# default, so the path a program takes runs as it ships.
	def test_exit_with_a_callback_parked_under_poll
		output = checkParked('poll')
		# The destructor's onLogout reaches the live application after the hook has
		# given up and Ruby has ended the callback.
		assert(ordered?(output, 'unwound', 'onLogout'), "onLogout after the callback ended\n#{output}")
	end

	def test_exit_with_a_callback_parked_under_start
		checkParked('start', 1)
	end

	def test_exit_with_a_callback_parked_under_block
		checkParked('block', 1)
	end

	def test_exit_with_a_callback_parked_in_an_initiator
		checkParked('initiator', 1)
	end

	# A threaded transport's stop() waits for the callbacks its connection threads
	# run, so the hook's stop() never returned, and Ruby never ended the parked
	# callback: the process hung (#240). The hook now leaves a transport whose
	# stop() has not returned by its deadline, as it leaves a reactor one.
	def test_exit_with_a_callback_parked_in_a_threaded_acceptor
		checkParked('threaded', 1)
	end

	def test_exit_with_a_callback_parked_in_a_threaded_initiator
		checkParked('threadedinitiator', 1)
	end

	# The hook keeps the close mutex of a transport it leaves with its stop() still
	# running: a close() made after the hook would otherwise take it, and delete
	# the transport before that stop() had read it for the last time (#276). On
	# the main thread such a close() raises, and the proc's pass deletes the
	# transport.
	def test_close_after_the_hook_left_a_transport_stopping
		status, output = runChild('ParkedExitChild.rb', TestPorts.free_port.to_s, 'threaded', '1', 'late', wait: 120)
		assert_match(/^parked=true$/, output)
		assert_match(/^lateClose=ThreadError$/, output)
		assert(ordered?(output, 'hookDone', 'unwound'), "the callback ended after the hook\n#{output}")
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# A thread's close() is still stopping a logged-on acceptor when the exit pass
	# runs (#276). The pass did not take close()'s mutex: its stop() returned with
	# close()'s, and one of them deleted the transport while the other's stop() was
	# still reading it, or found it gone and raised that it was still running. The
	# pass now leaves it to the close(), which deletes it and returns.
	def test_the_exit_pass_leaves_a_transport_another_thread_is_closing
		checkClosing('pass', 'reactor')
	end

	def test_the_exit_pass_leaves_a_transport_another_thread_is_closing_threaded
		checkClosing('pass', 'threaded')
	end

	# The script ends there: the hook leaves the transport, and the proc's pass
	# deletes it once Ruby has ended the closing thread, after every at_exit hook.
	def test_exit_while_another_thread_closes_a_transport
		checkClosing('exit', 'reactor')
	end

	def test_exit_while_another_thread_closes_a_transport_threaded
		checkClosing('exit', 'threaded')
	end

	# The last pass runs once Ruby has ended its other threads, so a mutex still
	# held then is a fiber's that will never resume: it closes the transport
	# without it, rather than leave it to be freed after its factories (#105).
	def test_the_last_exit_pass_closes_a_transport_whose_mutex_a_fiber_holds
		checkClosing('fiber', 'reactor')
	end

	# Ruby ends its other threads at exit and waits for each. A transport made meanwhile, in the ensure of such a
	# thread, gets none of the binding's own: nothing would end that one, and the process never exited (#334).
	def test_exit_with_a_transport_made_while_ruby_ends_its_threads
		%w[first second].each do |which|
			status, output = Dir.mktmpdir { |dir| runChild('LateTransportChild.rb', dir, which) }
			assert_match(/^last=true$/, output, which)
			assert_match(/^created=1$/, output, which)
			assert_match(/^threads=1$/, output, which)
			assert(status.success?, "#{which}: exit status #{status.inspect}\n#{output}")
		end
	end

	def checkTransports(kind, script = 'ExitChild.rb')
		Dir.mktmpdir do |dir|
			status, output = runChild(script, dir, TestPorts.free_port.to_s, kind)
			assert_match(/^loggedOn=true$/, output) if script == 'ExitChild.rb'
			assert(status.success?, "exit status #{status.inspect}\n#{output}")
			output
		end
	end

	def checkParked(mode, exitTimeout = nil)
		status, output = runChild('ParkedExitChild.rb', TestPorts.free_port.to_s, mode, *exitTimeout&.to_s, wait: 120)
		assert_match(/^parked=true$/, output)
		# The hook gave up, and then Ruby ended the parked callback.
		assert(ordered?(output, 'hookDone', 'unwound'), "the callback ended after the hook\n#{output}")
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
		output
	end

	def checkClosing(mode, family)
		status, output = runChild('ExitWhileClosingChild.rb', TestPorts.free_port.to_s, mode, family)
		assert_match(/^loggedOn=true$/, output)
		case mode
		when 'fiber'
			assert_match(/^releasedAfterPass=false$/, output)
			assert_match(/^idleReleasedAfterPass=true$/, output)
			assert_match(/^idleClose=nil$/, output) # the pass let go of the mutex it took
			assert_match(/^releasedAfterLastPass=true$/, output)
		when 'pass'
			assert_match(/^logoutSent=true$/, output) # close() is inside its stop(), waiting for the peer
			assert_match(/^releasedAfterPass=false$/, output)
			assert_match(/^close=nil$/, output)
			assert_match(/^released=true$/, output)
			assert_match(/^logDestroyed=other$/, output) # by the close()
		else
			assert_match(/^logoutSent=true$/, output)
			# Deleted by the proc's pass, on the main thread once the hook has run, and only then.
			lines = output.lines.map(&:chomp)
			hookDone = lines.index('hookDone')
			deletes = lines.each_index.select { |at| lines[at].start_with?('logDestroyed=') }
			assert(hookDone && !deletes.empty? && deletes.all? { |at| at > hookDone && lines[at] == 'logDestroyed=main' },
				"the transport deleted on the main thread after the hook\n#{output}")
		end
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# Whether output has a line first, and a line second after it.
	def ordered?(output, first, second)
		lines = output.lines.map(&:chomp)
		at = lines.index(first)
		!at.nil? && lines.drop(at + 1).include?(second)
	end

	# Runs script in a Ruby of its own; its exit status and output. Killed after wait seconds.
	def runChild(script, *args, wait: 60)
		reader, writer = IO.pipe
		pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby, File.join(__dir__, script), *args,
			out: writer, err: writer)
		writer.close
		status = nil
		(wait * 10).times do
			break if (status = Process.wait2(pid, Process::WNOHANG))
			sleep 0.1
		end
		unless status
			Process.kill('KILL', pid)
			status = Process.wait2(pid)
		end
		output = reader.read
		reader.close
		[status[1], output]
	end
end
