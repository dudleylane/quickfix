require 'rbconfig'
require 'test/unit'
require 'tmpdir'
require_relative 'ChildLoadPath'

# A transport's constructor, whose sessions call onCreate through the application, and a SynchronizedApplication's
# own methods wait for the wrapper's mutex while a callback a threaded transport dispatches holds it, and they wait
# without the GVL (#239). They held it, and the dispatched callback needed it to return: the process hung. So did a
# transport's delete, whose destructor calls onLogout for each session still logged on (#267); without the GVL, an
# interrupt from another thread can arrive during it, and the views it made are ended all the same. Each child runs
# in a process of its own, and one that hangs is killed: before #239 the first two did, and before #267 the close.
class HeldMutexTestCase < Test::Unit::TestCase
	TRANSPORTS = %w[SocketAcceptor SocketInitiator SSLSocketAcceptor SSLSocketInitiator ThreadedSocketAcceptor
	                ThreadedSocketInitiator ThreadedSSLSocketAcceptor ThreadedSSLSocketInitiator].freeze
	METHODS = %w[onCreate onLogon onLogout toAdmin toApp fromAdmin fromApp].freeze

	# Each transport made with the wrapper while a callback holds its mutex returns once the callback has, with its
	# session's onCreate called once. An acceptor's log, written in Ruby, saw the session created.
	def test_constructors_wait_without_the_gvl
		lines, status, output = runChild('constructors')
		assert_equal('true', lines['logged_on'], output)
		TRANSPORTS.each do |name|
			assert_equal('true', lines["#{name}.constructed"], "#{name}\n#{output}")
			assert_equal('1', lines["#{name}.oncreate"], "#{name}\n#{output}")
			assert_equal('true', lines["#{name}.logged"], "#{name}\n#{output}") if name.end_with?('Acceptor')
		end
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# Each of the wrapper's methods, called while a callback holds its mutex, returns once the callback has, having
	# called the application once.
	def test_synchronized_application_methods_wait_without_the_gvl
		lines, status, output = runChild('methods')
		assert_equal('true', lines['logged_on'], output)
		METHODS.each do |name|
			assert_equal('true', lines["#{name}.returned"], "#{name}\n#{output}")
			assert_equal('1', lines["#{name}.calls"], "#{name}\n#{output}")
		end
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# A constructor or method whose call is skipped (#228) is tried again and runs once; with a raise pending, the
	# raise is delivered and the call never made.
	def test_a_skipped_constructor_or_method_runs_once_or_not_at_all
		lines, status, output = runChild('skips')
		assert_equal('true', lines['constructed'], output)
		assert_equal('1', lines['oncreate'], output)
		assert_equal('true', lines['registered'], output)
		assert_equal('MyError', lines['constructor_raised'], output)
		assert_equal('0', lines['raised_oncreate'], output)
		assert_equal('false', lines['raised_registered'], output)
		assert_equal('true', lines['made_again'], output)
		assert_equal('1', lines['method_calls'], output)
		assert_equal('MyError', lines['method_raised'], output)
		assert_equal('0', lines['raised_method_calls'], output)
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# close() of a reactor acceptor logged on through the wrapper, while a callback holds the wrapper's mutex, returns
	# once the callback has, its destructor having called onLogout once; a thread collected garbage throughout the
	# delete (#201, #223). The at_exit hook's pass deletes a second one the same way. Their destructors destroyed every
	# log their Ruby factory made.
	def test_close_and_the_exit_hook_delete_without_the_gvl
		lines, status, output = runChild('close')
		assert_equal('true', lines['logged_on'], output)
		assert_equal('true', lines['reactor_logged_on'], output)
		assert_equal('true', lines['parking_at_close'], output)
		assert_equal('true', lines['closed'], output)
		assert_equal('1', lines['onlogout'], output)
		assert_equal('ObjectPreviouslyDeleted', lines['method_after_close'], output)
		assert_equal('true', lines['hook_reactor_logged_on'], output)
		assert_equal('true', lines['parking_at_hook'], output)
		assert_equal('true', lines['hook_closed'], output)
		assert_equal('', lines['hook_wrote'], output)
		assert_equal('1', lines['hook_onlogout'], output)
		assert_operator(lines['logs_created'].to_i, :>, 0, output)
		assert_equal(lines['logs_created'], lines['logs_destroyed'], output)
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# A delete whose call is skipped (#228) is tried again and runs once; with a raise pending, the raise is delivered
	# and the transport left as it was -- logged on, registered and owned by its object, whose close() deletes it.
	def test_a_skipped_delete_runs_once_or_not_at_all
		lines, status, output = runChild('delete-skips')
		assert_equal('true', lines['reactor_logged_on'], output)
		assert_equal('true', lines['destroyed'], output)
		assert_equal('1', lines['destroyed_onlogout'], output)
		assert_equal('ObjectPreviouslyDeleted', lines['method_after_destroy'], output)
		assert_equal('true', lines['raised_reactor_logged_on'], output)
		assert_equal('MyError', lines['delete_raised'], output)
		assert_equal('0', lines['raised_onlogout'], output)
		assert_equal('true', lines['kept_logged_on'], output)
		assert_equal('true', lines['kept_registered'], output)
		assert_equal('1', lines['closed_onlogout'], output)
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	# Each interrupt must land in close(): a raise is rescued there, and a kill leaves no value. Then the view onLogout
	# kept is checked without being called, and called only once ended.
	def test_an_interrupt_during_the_delete_still_ends_its_views
		lines, status, output = runChild('delete-interrupted')
		{ 'raise' => ':raised', 'kill' => 'nil' }.each do |how, closer|
			assert_equal('true', lines["#{how}_reactor_logged_on"], output)
			assert_equal(closer, lines["#{how}_closer"], output)
			assert_equal('true', lines["#{how}_view_made"], output)
			assert_equal('true', lines["#{how}_view_ended"], output)
			assert_equal('true', lines["#{how}_owner_cleared"], output)
			assert_equal('true', lines["#{how}_not_dying"], output)
			assert_equal('ObjectPreviouslyDeleted', lines["#{how}_view_call"], output)
			assert_equal('nil', lines["#{how}_second_close"], output)
		end
		assert_equal('true', lines['end'], output)
		assert(status.success?, "exit status #{status.inspect}\n#{output}")
	end

	def runChild(mode)
		Dir.mktmpdir do |dir|
			child = File.join(__dir__, 'HeldMutexChild.rb')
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
