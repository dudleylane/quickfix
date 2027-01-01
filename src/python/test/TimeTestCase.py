import quickfix as fix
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

if __name__ == '__main__':
	unittest.main()
