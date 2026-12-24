require 'rbconfig'
require 'test/unit'
require_relative 'ChildLoadPath'

# An exception that crosses between Ruby and the engine leaves nothing behind (GHSA-qqx2-5vrv-ww8r). Two leaks did:
# - A C++ exception was raised into Ruby from inside its handler, which the raise left by longjmp: the runtime never
#   freed the exception, nor the wrapper the call's closure and the arguments SWIG had converted. ExceptionTestCase
#   checks the cause, a handler that never ended.
# - A callback that raised an exception the engine expects threw past SWIG's delete of the callback's arguments
#   (src/ruby/swig.sh now holds them on the stack).
# So a peer grew the process with every message that made a callback raise: an order without a field the application
# reads, or each Logon it refused, before any logon. The measure is the bytes in use (mallinfo2) for each exception,
# once warm, in a process of its own. mallinfo2 does not see AddressSanitizer's allocator, so under it this checks only
# that the exceptions cross.
class ExceptionLeakTestCase < Test::Unit::TestCase
	# An array of two arguments took 32 bytes, the least of what was left behind. What passes is within 2.
	LIMIT = 8.0

	def test_an_exception_that_crosses_leaves_nothing_behind
		lines, output = runChild
		%w[to_ruby to_ruby_with_text from_from_app from_from_admin from_to_app].each do |way|
			assert_match(/\A-?\d+\.\d+\z/, lines[way], "#{way}: #{output}")
			assert_operator(lines[way].to_f, :<, LIMIT, "bytes in use for each exception, #{way}: #{output}")
		end
	end

	private

	def runChild
		reader, writer = IO.pipe
		child = File.join(__dir__, 'ExceptionLeakChild.rb')
		pid = Process.spawn(ChildLoadPath.environment, RbConfig.ruby, child, out: writer, err: writer)
		writer.close
		status = nil
		1800.times do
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
		assert_equal('true', lines['done'], output)
		[lines, output]
	end
end
