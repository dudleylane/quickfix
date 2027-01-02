require 'quickfix_ruby'
require 'test/unit'

# Two objects for one moment were unequal, and none was before another (#375).
class TimeTestCase < Test::Unit::TestCase

	def test_equalByValue
		time, same = Array.new(2) { Quickfix::UtcTimeStamp.new(12, 0, 0, 30, 12, 2026) }
		later = Quickfix::UtcTimeStamp.new(12, 0, 1, 30, 12, 2026)
		assert_equal(time, same)
		assert_equal(time.hash, same.hash)
		assert_equal(2, { time => 1, same => 2, later => 3 }.size)
		assert_not_equal(time, later)
		assert_not_equal(time, 'text')
		assert_equal(Quickfix::UtcTimeOnly.new(12, 0, 0), Quickfix::UtcTimeOnly.new(12, 0, 0))
	end

	def test_inOrder
		times = [[1, 1969], [2, 1969], [1, 2026], [2, 2026]].map { |second, year| Quickfix::UtcTimeStamp.new(12, 0, second, 30, 12, year) }
		times.each_cons(2) { |earlier, later| assert(earlier < later && later > earlier && earlier <= later && !(later <= earlier)) }
		assert_equal(times, times.shuffle.sort)
		assert_raise(ArgumentError) { times.first < 5 }
		assert(times[1].between?(times[0], times[2]))
		assert_equal(0, times[0] <=> times[0])
	end

	# nil ended the process (#411).
	def test_noTime
		[Quickfix::UtcTimeStamp, Quickfix::LocalTimeStamp, Quickfix::UtcTimeOnly, Quickfix::LocalTimeOnly, Quickfix::UtcDate,
		 Quickfix::LocalDate, Quickfix::FieldMap].each { |make| assert_raise_kind_of(RuntimeError, make.name) { make.new(nil) } }
		assert_raise_kind_of(RuntimeError) { Quickfix::UtcTimeStamp.new(nil, 5) }
		assert_raise_kind_of(RuntimeError) { Quickfix::UtcTimeStamp.new(nil, 5, 3) }
		assert_raise_kind_of(RuntimeError) { Quickfix::Group.new(453, 448, nil) }
	end

	# getTmUtc() gave an object that Ruby could not read, and nobody freed it (#411).
	def test_partsOfATime
		tm = Quickfix::UtcTimeStamp.new(12, 30, 15, 30, 12, 2026).getTmUtc
		assert_equal([126, 11, 30, 12, 30, 15], [tm.tm_year, tm.tm_mon, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec])
		assert_equal(30, Quickfix::UtcTimeStamp.new(tm).getMinute)
	end
end
