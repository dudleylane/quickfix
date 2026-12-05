require 'rbconfig'
require 'test/unit'
require_relative 'ChildLoadPath'

# A threaded initiator a poll() has left running (#256), or a threaded acceptor block() has (#263): its engine threads
# run until stop(), but only the script's references held the transport, so once it dropped them the GC freed the
# transport under those threads ([BUG] Segmentation fault). The binding now pins it until a stop() that stops it.
# Each case runs RunningChild.rb in a process of its own, so that a crash is a failure here.
class RunningTestCase < Test::Unit::TestCase

	def test_a_polled_threaded_initiator_dropped
		lines, output = child('drop')
		assert_equal('true', lines['pinned'], output)
		assert_equal('false', lines['collected'], output)          # held: the drop did not free it
		assert_equal('true', lines['answered_after_drop'], output) # and it still runs the session
		assert_equal('true', lines['peer_saw_logout'], output)     # until the at_exit hook stops it, gracefully
	end

	def test_a_polled_threaded_initiator_at_exit
		lines, output = child('exit')
		assert_equal('true', lines['pinned'], output)
		assert_equal('true', lines['peer_saw_logout'], output)
	end

	def test_a_stopped_one_is_released
		lines, output = child('stop_then_drop')
		assert_equal('true', lines['stopped'], output)
		assert_equal('true', lines['released'], output)
		assert_equal('true', lines['collected'], output)
	end

	# A block() that takes the initiator over from poll() is stopped by a thread of its own when its Ruby thread is
	# killed, not through stop(): block()'s wrapper releases the pin as it returns.
	def test_a_killed_block_releases_it
		lines, output = child('block_kill')
		assert_equal('true', lines['blocking'], output)
		assert_equal('true', lines['killed'], output)
		assert_equal('true', lines['stopped'], output)
		assert_equal('true', lines['released'], output)
	end

	# Only the threaded initiators' poll() starts threads that outlive it: a reactor transport's runs only in the call,
	# and a threaded acceptor's binds its listeners and starts no thread.
	def test_only_a_threaded_initiator_is_pinned
		lines, output = child('kinds')
		%w[threaded_initiator threaded_ssl_initiator].each do |name|
			assert_equal('true', lines["#{name}_running"], output)
			assert_equal('true', lines["#{name}_pinned"], output)
			assert_equal('true', lines["#{name}_delete_refused"], output)
		end
		%w[socket_initiator ssl_initiator
		   socket_acceptor threaded_acceptor ssl_acceptor threaded_ssl_acceptor].each do |name|
			assert_equal('true', lines["#{name}_running"], output)
			assert_equal('false', lines["#{name}_pinned"], output)
		end
		%w[socket_initiator threaded_initiator ssl_initiator threaded_ssl_initiator
		   socket_acceptor threaded_acceptor ssl_acceptor threaded_ssl_acceptor].each do |name|
			assert_equal('true', lines["#{name}_released"], output)
			assert_equal('true', lines["#{name}_closed"], output)
		end
	end

	# A threaded acceptor's block() returns once its listeners are started, the acceptor running (#263): the binding
	# now pins it as poll() pins a threaded initiator, until a stop() that stops it.
	def test_a_blocked_threaded_acceptor_dropped
		lines, output = child('acceptor_drop')
		assert_equal('true', lines['running'], output)
		assert_equal('true', lines['pinned'], output)
		assert_equal('true', lines['logged_on'], output)
		assert_equal('false', lines['collected'], output)          # held: the drop did not free it
		assert_equal('true', lines['answered_after_drop'], output) # and it still runs the session
		assert_equal('true', lines['peer_saw_logout'], output)     # until the at_exit hook stops it, gracefully
	end

	def test_a_blocked_threaded_acceptor_at_exit
		lines, output = child('acceptor_exit')
		assert_equal('true', lines['pinned'], output)
		assert_equal('true', lines['peer_saw_logout'], output)
	end

	def test_a_stopped_blocked_threaded_acceptor_is_released
		lines, output = child('acceptor_stop_then_drop')
		assert_equal('true', lines['stopped'], output)
		assert_equal('true', lines['released'], output)
		assert_equal('true', lines['collected'], output)
	end

	# start() runs block() on a Ruby thread, which ends at once for a threaded acceptor: pinned the same way.
	def test_a_started_threaded_acceptor_dropped
		lines, output = child('acceptor_start_drop')
		assert_equal('true', lines['start_thread_ended'], output)
		assert_equal('true', lines['pinned'], output)
		assert_equal('false', lines['collected'], output)
		assert_equal('true', lines['answered_after_drop'], output)
		assert_equal('true', lines['peer_saw_logout'], output)
	end

	def test_a_block_pins_each_threaded_acceptor
		lines, output = child('blocked_kinds')
		%w[threaded_acceptor threaded_ssl_acceptor].each do |name|
			assert_equal('true', lines["#{name}_running"], output)
			assert_equal('true', lines["#{name}_pinned"], output)
			assert_equal('true', lines["#{name}_delete_refused"], output)
			assert_equal('true', lines["#{name}_released"], output)
			assert_equal('true', lines["#{name}_closed"], output)
		end
	end

	def child(mode)
		reader, writer = IO.pipe
		pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby, File.join(__dir__, 'RunningChild.rb'), mode,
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
		assert_no_match(/Sanitizer|\[BUG\]/, output)
		lines = output.lines.map(&:chomp).select { |line| line.include?('=') }.to_h { |line| line.split('=', 2) }
		assert_equal('true', lines['end'], output)
		[lines, output]
	end
end
