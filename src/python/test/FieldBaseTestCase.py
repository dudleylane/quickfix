import quickfix as fix
import unittest

class FieldBaseTestCase(unittest.TestCase):

	def setUp(self):
		self.object = fix.FieldBase( 12, "VALUE" )

	def test_set(self):
		self.object.setString("VALUE")
		self.assertTrue(self.object.getFixString() == "12=VALUE\001")
		self.assertTrue(self.object.getTotal() == 542)
		self.assertTrue(self.object.getLength() == 9)
		self.object.setString("VALUF")
		self.assertTrue(self.object.getFixString() == "12=VALUF\001")
		self.assertTrue(self.object.getTotal() == 543)
		self.assertTrue(self.object.getLength() == 9)
		self.object.setTag(13)
		self.assertTrue(self.object.getFixString() == "13=VALUF\001")
		self.assertTrue(self.object.getTotal() == 544)
		self.assertTrue(self.object.getLength() == 9)

	# The fields that hold a sequence number take every one the library knows (#344).
	def test_sequenceNumbers(self):
		fields = (
			fix.BeginSeqNo, fix.EndSeqNo, fix.MsgSeqNum, fix.NewSeqNo, fix.RefSeqNum, fix.LastMsgSeqNumProcessed,
			fix.HopRefID, fix.NextExpectedMsgSeqNum, fix.ApplSeqNum, fix.ApplBegSeqNum, fix.ApplEndSeqNum,
			fix.ApplLastSeqNum, fix.RefApplLastSeqNum, fix.ApplNewSeqNum)
		for field in fields:
			for number in (2147483648, 18446744073709551615):
				with self.subTest(field=field.__name__, number=number):
					self.assertEqual(field(number).getValue(), number)
					message = fix.Message()
					message.setField(fix.StringField(field().getTag(), str(number)))
					read = field()
					message.getField(read)
					self.assertEqual(read.getValue(), number)

if __name__ == '__main__':
	unittest.main()
