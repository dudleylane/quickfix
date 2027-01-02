import quickfix as fix
import subprocess
import sys
import unittest

class TimeTestCase(unittest.TestCase):

	# += left None in the variable, and an object that nobody would free (#373).
	def test_secondsAddedToATimeStamp(self):
		for make in (fix.UtcTimeStamp, fix.LocalTimeStamp):
			with self.subTest(make=make.__name__):
				stamp = made = make(23, 59, 59, 30, 12, 2026)
				stamp += 2
				self.assertIs(stamp, made)
				self.assertTrue(stamp.thisown)
				self.assertEqual((stamp.getDay(), stamp.getHour(), stamp.getSecond()), (31, 0, 1))

	def test_secondsAddedToATimeOfDay(self):
		for make in (fix.UtcTimeOnly, fix.LocalTimeOnly):
			with self.subTest(make=make.__name__):
				time = made = make(23, 59, 59)
				time += 2
				self.assertIs(time, made)
				self.assertTrue(time.thisown)
				self.assertEqual((time.getHour(), time.getMinute(), time.getSecond()), (0, 0, 1))
				self.assertEqual(time.getJulianDate(), 0)

	# A time_t was an object that Python could not read, and no number was taken for one (#374).
	def test_secondsSince1970(self):
		self.assertEqual(fix.UtcTimeStamp(12, 0, 0, 30, 12, 2026).getTimeT(), 1798632000)
		self.assertEqual(fix.UtcTimeStamp(1798632000).getTimeT(), 1798632000)
		self.assertEqual(fix.UtcTimeStamp(1798632000, 250).getMillisecond(), 250)
		self.assertEqual(fix.DateTime.fromUtcTimeT(1798632000, 250000, 6).getMillisecond(), 250)
		self.assertEqual(fix.UtcTimeOnly(1798632000).getHour(), 12)
		self.assertEqual(fix.UtcTimeStamp(4102444800).getYear(), 2100)
		# Three numbers are an hour, a minute and a second.
		self.assertEqual(fix.UtcTimeStamp(12, 30, 15).getMinute(), 30)

	# Two objects for one moment were unequal, and none was before another (#375).
	def test_equalByValue(self):
		for make in (fix.UtcTimeStamp, fix.LocalTimeStamp, fix.UtcTimeOnly, fix.LocalTimeOnly):
			with self.subTest(make=make.__name__):
				time, same, other = make(12, 0, 0, 250), make(12, 0, 0, 250), make(12, 0, 0, 251)
				if make in (fix.UtcTimeStamp, fix.LocalTimeStamp):  # made of a time of day alone, their date is today's
					same.set(time)
					other.setYMD(1969, 12, 31)
				self.assertTrue(time == same)
				self.assertFalse(time != same)
				self.assertEqual(hash(time), hash(same))
				self.assertEqual(len({time, same, other}), 2)
				self.assertNotEqual(time, other)
				self.assertNotEqual(time, 'text')

	def test_inOrder(self):
		times = [fix.UtcTimeStamp(12, 0, second, 30, 12, year) for year in (1969, 2026) for second in (1, 2)]
		for earlier, later in zip(times, times[1:]):
			self.assertTrue(earlier < later and earlier <= later and later > earlier and later >= earlier)
			self.assertFalse(later < earlier or later <= earlier)
		self.assertTrue(times[0] <= times[0] and times[0] >= times[0])
		self.assertRaises(TypeError, lambda: times[0] < 5)

	# None ended the process (#411).
	def test_noTime(self):
		for make in (fix.UtcTimeStamp, fix.LocalTimeStamp, fix.UtcTimeOnly, fix.LocalTimeOnly, fix.UtcDate, fix.LocalDate):
			with self.subTest(make=make.__name__):
				self.assertRaises(TypeError, make, None)
		self.assertRaises(TypeError, fix.UtcTimeStamp, None, 5)
		self.assertRaises(TypeError, fix.UtcTimeStamp, None, 5, 3)
		self.assertRaises(TypeError, fix.FieldMap, None)
		self.assertRaises(TypeError, fix.Group, 453, 448, None)

	# getTmUtc() gave an object that Python could not read. Nobody freed it, and SWIG said so on stdout (#411).
	def test_partsOfATime(self):
		tm = fix.UtcTimeStamp(12, 30, 15, 30, 12, 2026).getTmUtc()
		self.assertEqual((tm.tm_year, tm.tm_mon, tm.tm_mday), (126, 11, 30))
		self.assertEqual((tm.tm_hour, tm.tm_min, tm.tm_sec), (12, 30, 15))
		self.assertEqual(fix.UtcTimeStamp(tm).getMinute(), 30)
		child = subprocess.run([sys.executable, '-c', 'import quickfix as fix; fix.UtcTimeStamp().getTmUtc()'], capture_output=True)
		self.assertEqual((child.returncode, child.stdout), (0, b''))

if __name__ == '__main__':
	unittest.main()
