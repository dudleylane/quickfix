require 'quickfix_ruby'
require 'rbconfig'
require 'ripper'
require 'test/unit'

# Inside module Quickfix, a bare Exception, RuntimeError or Symbol is the FIX class of that name and not Ruby's.
# quickfix_ruby.rb is all inside it, and rescued FIX's where it needed Ruby's: nothing says so, the rescue just never
# applies (#386). So each such name is written with its scope there, ::Exception or Quickfix::Exception.
class HiddenNamesTestCase < Test::Unit::TestCase
	def test_the_script_writes_each_hidden_name_with_its_scope
		ruby = IO.popen([RbConfig.ruby, '--disable=gems', '-e', 'puts Object.constants'], &:read).split
		hidden = Quickfix.constants.map(&:to_s) & ruby
		script = $LOADED_FEATURES.grep(%r{/quickfix_ruby\.rb\z}).first
		tokens = Ripper.lex(File.read(script)).reject { |_, type, _| type == :on_sp }
		bare = tokens.each_cons(2).select do |before, (_, type, text)|
			type == :on_const && hidden.include?(text) && before[2] != '::'
		end
		assert_equal([], bare.map { |_, ((line, _), _, text)| "line #{line}: #{text}" })
	end
end
