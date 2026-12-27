require 'quickfix_ruby'
require 'test/unit'

class FieldBaseTestCase < Test::Unit::TestCase

	def setup
		@object = Quickfix::FieldBase.new( 12, "VALUE" )
	end

	def test_set
		@object.setString("VALUE")
		assert(@object.getFixString() == "12=VALUE\001")
		assert(@object.getTotal() == 542)
		assert(@object.getLength() == 9)
		@object.setString("VALUF")
		assert(@object.getFixString() == "12=VALUF\001")
		assert(@object.getTotal() == 543)
		assert(@object.getLength() == 9)
		@object.setTag(13)
		assert(@object.getFixString() == "13=VALUF\001")
		assert(@object.getTotal() == 544)
		assert(@object.getLength() == 9)
	end

	# The fields that hold a sequence number take every one the library knows (#344).
	def test_sequenceNumbers
		fields = [
			Quickfix::BeginSeqNo, Quickfix::EndSeqNo, Quickfix::MsgSeqNum, Quickfix::NewSeqNo, Quickfix::RefSeqNum,
			Quickfix::LastMsgSeqNumProcessed, Quickfix::HopRefID, Quickfix::NextExpectedMsgSeqNum,
			Quickfix::ApplSeqNum, Quickfix::ApplBegSeqNum, Quickfix::ApplEndSeqNum, Quickfix::ApplLastSeqNum,
			Quickfix::RefApplLastSeqNum, Quickfix::ApplNewSeqNum]
		fields.product([2147483648, 18446744073709551615]) do |field, number|
			assert_equal(number, field.new(number).getValue, field.name)
			message = Quickfix::Message.new
			message.setField(Quickfix::StringField.new(field.field, number.to_s))
			read = field.new
			message.getField(read)
			assert_equal(number, read.getValue, field.name)
		end
	end
end
