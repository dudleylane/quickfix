require 'rbconfig'
require 'test/unit'
require_relative 'ChildLoadPath'

# Ruby's M:N thread scheduler, which RUBY_MN_THREADS above zero turns on from Ruby 3.3, runs Ruby threads on a shared
# pool of native threads, and the binding keeps per-thread state in C++, one copy per native thread: under it, a second
# Ruby thread calling the binding while a threaded transport's callback ran crashed the process within a second. So the
# binding refuses to load when the VM has M:N on, which it reports in RUBY_DESCRIPTION (#277). Each case runs in a
# process of its own, started with the setting it needs.
class MnThreadsTestCase < Test::Unit::TestCase

	def test_refused_under_the_m_n_scheduler
		%w[1 2].each { |value| checkRefused(value) }
	end

	# Ruby read the setting when it started: deleting it from ENV leaves M:N on, and the binding still refuses.
	def test_refused_when_the_script_deleted_the_setting
		checkRefused('1', 'unset')
	end

	# Setting it from the script turns nothing on, and the binding loads.
	def test_loads_when_the_script_set_the_setting_itself
		checkLoaded(nil, 'set')
	end

	def test_loads_with_the_m_n_scheduler_off
		[nil, '0', 'abc'].each { |value| checkLoaded(value) }
	end

	private

	def checkRefused(value, mode = 'plain')
		status, output = runChild(value, mode)
		where = "RUBY_MN_THREADS=#{value.inspect} #{mode}:\n#{output}"
		assert_match(/^refused=LoadError: .*unset RUBY_MN_THREADS/, output, where)
		assert_no_match(/^loaded=/, output, where)
		assert_match(/^classes=none$/, output, where) # refused before ../quickfix.i defined any class
		assert_match(/^again=LoadError$/, output, where)
		assert_match(/^trapped=true$/, output, where) # and before the binding reset SIGINT
		assert(status.success?, "exit status #{status.inspect}, #{where}")
	end

	def checkLoaded(value, mode = 'plain')
		status, output = runChild(value, mode)
		where = "RUBY_MN_THREADS=#{value.inspect} #{mode}:\n#{output}"
		assert_match(/^mn=false$/, output, where)
		assert_match(/^loaded=true$/, output, where)
		assert_match(%r{^works=FIX\.4\.2:A->B$}, output, where)
		assert(status.success?, "exit status #{status.inspect}, #{where}")
	end

	# nil: the child starts without the setting, whatever this process has.
	def runChild(value, mode)
		reader, writer = IO.pipe
		pid = Process.spawn(ChildLoadPath.environment.merge('RUBY_MN_THREADS' => value), RbConfig.ruby,
			File.join(__dir__, 'MnThreadsChild.rb'), mode, out: writer, err: writer)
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
		[status[1], output]
	end
end
