# Run by MnThreadsTestCase in a process of its own (#277), started with RUBY_MN_THREADS as each test needs. The binding
# refuses to load when Ruby's M:N thread scheduler is on, and refuses first thing: none of its classes is defined
# afterwards, and SIGINT still reaches the script's own trap, where a loaded binding resets it to the default.
#   MnThreadsChild.rb MODE
# MODE: plain (require the binding), unset (delete RUBY_MN_THREADS from ENV first: Ruby read it when it started), or
# set (set it to 1 first, though Ruby started without it).
$stdout.sync = true
puts "mn=#{RUBY_DESCRIPTION.include?(' +MN')}"
trapped = false
trap('INT') { trapped = true }
ENV.delete('RUBY_MN_THREADS') if ARGV[0] == 'unset'
ENV['RUBY_MN_THREADS'] = '1' if ARGV[0] == 'set'
begin
	require 'quickfix_ruby'
	puts 'loaded=true'
	puts "works=#{Quickfix::SessionID.new('FIX.4.2', 'A', 'B').toString}"
	exit
rescue LoadError => e
	puts "refused=#{e.class.name}: #{e.message}"
end
puts "classes=#{defined?(Quickfix::SessionID) ? 'defined' : 'none'}"
again = begin
	require 'quickfix_ruby'
	'loaded'
rescue LoadError => e
	e.class.name
end
puts "again=#{again}"
Process.kill('INT', Process.pid)
deadline = Time.now + 10
sleep 0.01 until trapped || Time.now > deadline
puts "trapped=#{trapped}"
