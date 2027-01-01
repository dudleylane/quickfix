package com.dudleylane.quickfix.test;

import com.dudleylane.quickfix.*;

public class MessageTests {
    static String wire() {
        Message message = Fixture.order("ORDERID");
        message.getHeader().setField(8, "FIX.4.2");
        message.getHeader().setField(49, "CLIENT");
        message.getHeader().setField(56, "SERVER");
        message.getHeader().setField(34, "1");
        message.getHeader().setField(52, "20261025-10:00:00.000");
        return message.toString();
    }

    public void testRoundTrip() {
        String wire = wire();
        Check.isTrue(wire.startsWith("8=FIX.4.2\u00019="), "begins with BeginString and BodyLength: " + wire);
        Check.isTrue(wire.contains("\u000110="), "ends with a CheckSum");
        Message parsed = new Message(wire);
        Check.equal("D", parsed.getHeader().getField(35), "MsgType in the header");
        Check.equal("ORDERID", parsed.getField(11), "ClOrdID in the body");
        Check.isTrue(!parsed.isSetField(35), "MsgType is not a body field");
        Check.isTrue(parsed.isApp(), "an application message");
        Check.equal(wire, parsed.toString(), "serialises back to the same bytes");
    }

    public void testAMissingFieldIsFieldNotFound() {
        Message message = new Message(wire());
        FieldNotFound e = Check.raises(FieldNotFound.class, () -> message.getField(58));
        Check.equal(58, e.getField(), "the tag");
    }

    public void testGarbageIsInvalidMessage() {
        Check.raises(InvalidMessage.class, () -> new Message("garbage"));
    }

    public void testOneMessageParsesMany() {
        Message message = new Message();
        for (int i = 0; i < 1000; ++i) {
            message.setString(wire());
            Check.equal("LNUX", message.getField(55), "reused message " + i);
        }
    }

    public void testRepeatingGroups() {
        Message message = new Message();
        message.getHeader().setField(35, "V");
        for (String symbol : new String[] {"IBM", "MSFT", "LNUX"}) {
            Group group = new Group(146, 55);
            group.setField(55, symbol);
            message.addGroup(group);
        }
        Check.equal(3L, message.groupCount(146), "group count");
        Check.equal("3", message.getField(146), "the count field");
        Group second = new Group(146, 55);
        message.getGroup(2, 146, second);
        Check.equal("MSFT", second.getField(55), "the second instance");
        Check.isTrue(message.hasGroup(3, 146), "a third instance");
        Check.isTrue(!message.hasGroup(4, 146), "no fourth");
    }

    public void testCopiesAreIndependent() {
        Message original = new Message(wire());
        Message copy = new Message(original);
        copy.setField(55, "IBM");
        Check.equal("LNUX", original.getField(55), "the original keeps its value");
        Check.equal("IBM", copy.getField(55), "the copy has its own");
    }

    public void testDataFieldsCarryAnyBytes() {
        byte[] data = new byte[256];
        for (int i = 0; i < data.length; ++i) {
            data[i] = (byte) i; // every byte, the SOH (1) and NUL among them
        }
        Message message = new Message();
        message.getHeader().setField(8, "FIX.4.2");
        message.getHeader().setField(35, "D");
        message.getHeader().setField(49, "CLIENT");
        message.getHeader().setField(56, "SERVER");
        message.getHeader().setField(34, "1");
        message.getHeader().setField(52, "20261025-10:00:00.000");
        message.setField(11, "ID");
        message.setField(95, Integer.toString(data.length)); // RawDataLength, then RawData
        message.setFieldBytes(96, data);
        Check.isTrue(java.util.Arrays.equals(data, message.getFieldBytes(96)), "read back as set");
        byte[] wire = message.toBytes();
        // The SOH inside RawData ends a field without a dictionary; with one, RawDataLength says where it ends.
        Message parsed = new Message();
        parsed.setBytes(wire, false, new DataDictionary(Fixture.spec("FIX42")));
        Check.isTrue(java.util.Arrays.equals(data, parsed.getFieldBytes(96)), "the parse kept every byte");
        Check.isTrue(java.util.Arrays.equals(wire, parsed.toBytes()), "and the message round-trips as bytes");
    }

    /** Each of these gave an object that Java could not read (#374). */
    public void testTypeAndVersionAsText() {
        Check.equal("D", quickfix.identifyType(wire()), "the type of a raw message");
        Check.raises(MessageParseError.class, () -> quickfix.identifyType("8=FIX.4.2"));
        Check.equal("4", Message.toApplVerID("FIX.4.2"), "the ApplVerID of FIX.4.2");
        Check.equal("FIX.4.2", Message.toBeginString("4"), "and back");
    }

    public void testSecondsSince1970() {
        Check.equal(1798632000L, new UtcTimeStamp(12, 0, 0, 30, 12, 2026).getTimeT(), "a time's seconds");
        Check.equal(1798632000L, new UtcTimeStamp(1798632000L).getTimeT(), "and back");
        Check.equal(250, DateTime.fromUtcTimeT(1798632000L, 250000, 6).getMillisecond(), "with microseconds");
        Check.equal(2100, new UtcTimeStamp(4102444800L).getYear(), "after 2038");
        Check.equal(30, new UtcTimeStamp(12, 30, 15).getMinute(), "three ints are an hour, a minute and a second");
    }
}
