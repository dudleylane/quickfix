package com.dudleylane.quickfix.test;

import com.dudleylane.quickfix.*;

public class FieldTests {
    public void testStringField() {
        StringField field = new StringField(55, "LNUX");
        Check.equal(55, field.getTag(), "tag");
        Check.equal("LNUX", field.getValue(), "value");
        Check.equal("55=LNUX\u0001", field.getFixString(), "FIX string");
        field.setValue("IBM");
        Check.equal("IBM", field.getString(), "after setValue");
    }

    public void testTypedFields() {
        Check.equal(100, new IntField(38, 100).getValue(), "int");
        Check.equal(12.5, new DoubleField(44, 12.5).getValue(), "double");
        Check.isTrue(new BoolField(43, true).getValue(), "bool");
        Check.equal('1', new CharField(54, '1').getValue(), "char");
    }

    public void testABadValueIsTheEnginesIncorrectDataFormat() {
        IntField field = new IntField(38);
        field.setString("not a number");
        IncorrectDataFormat e = Check.raises(IncorrectDataFormat.class, field::getValue);
        Check.equal(38, e.getField(), "the field it names");
        Check.isTrue(e instanceof FIXException, "a FIXException");
        Check.isTrue(e.getMessage().contains("38"), "the message names the tag: " + e.getMessage());
    }

    /** Two objects for one moment were unequal, and so were two fields (#375). */
    public void testEqualByValue() {
        UtcTimeStamp time = new UtcTimeStamp(12, 0, 0, 30, 12, 2026);
        UtcTimeStamp same = new UtcTimeStamp(12, 0, 0, 30, 12, 2026);
        Check.equal(time, same, "one moment");
        Check.equal(time.hashCode(), same.hashCode(), "its hash");
        Check.equal(new UtcTimeOnly(12, 0, 0), new UtcTimeOnly(12, 0, 0), "one time of day");
        Check.isTrue(!time.equals(new UtcTimeStamp(12, 0, 1, 30, 12, 2026)), "a second later");
        Check.isTrue(!time.equals("text"), "something else");
        Check.equal(new StringField(55, "LNUX"), new StringField(55, "LNUX"), "one field");
        Check.equal(new StringField(55, "LNUX").hashCode(), new StringField(55, "LNUX").hashCode(), "a field's hash");
        Check.isTrue(!new StringField(55, "LNUX").equals(new StringField(48, "LNUX")), "another tag");
        Check.isTrue(!new StringField(55, "LNUX").equals(new StringField(55, "IBM")), "another value");
    }

    public void testTimesInOrder() {
        java.util.TreeSet<UtcTimeStamp> times = new java.util.TreeSet<>();
        for (int year : new int[] {2026, 1969}) {
            for (int second : new int[] {2, 1, 2}) {
                times.add(new UtcTimeStamp(12, 0, second, 30, 12, year));
            }
        }
        Check.equal(4, times.size(), "each moment once");
        Check.equal(1969, times.first().getYear(), "the earliest");
        Check.equal(1, times.first().getSecond(), "its second");
        Check.equal(2026, times.last().getYear(), "the latest");
        Check.equal(2, times.last().getSecond(), "its second");
    }

    /** A null ended the JVM (#411). */
    public void testNoTime() {
        Check.raises(NullPointerException.class, () -> new UtcTimeStamp((Tm) null));
        Check.raises(NullPointerException.class, () -> new LocalTimeOnly((Tm) null, 5));
        Check.raises(NullPointerException.class, () -> new UtcDate((Tm) null));
        Check.raises(NullPointerException.class, () -> new FieldMap((SWIGTYPE_p_int) null));
        Check.raises(NullPointerException.class, () -> new Group(453, 448, (SWIGTYPE_p_int) null));
    }

    /** getTmUtc() gave an object that Java could not read, and nobody freed it (#411). */
    public void testPartsOfATime() {
        Tm tm = new UtcTimeStamp(12, 30, 15, 30, 12, 2026).getTmUtc();
        Check.equal(126, tm.getTm_year(), "years since 1900");
        Check.equal(11, tm.getTm_mon(), "months since January");
        Check.equal(30, tm.getTm_mday(), "the day");
        Check.equal(12, tm.getTm_hour(), "the hour");
        Check.equal(30, new UtcTimeStamp(tm).getMinute(), "and back");
    }
}
