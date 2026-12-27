/****************************************************************************
** Copyright (c) 2001-2014
**
** This file is part of the QuickFIX FIX Engine
**
** This file may be distributed under the terms of the quickfixengine.org
** license as defined by quickfixengine.org and appearing in the file
** LICENSE included in the packaging of this file.
**
** This file is provided AS IS with NO WARRANTY OF ANY KIND, INCLUDING THE
** WARRANTY OF DESIGN, MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE.
**
** See http://www.quickfixengine.org/LICENSE for licensing information.
**
** Contact ask@quickfixengine.org if any conditions of this licensing are
** not clear to you.
**
****************************************************************************/

#include "config.h"

#include "Message.h"
#include "Utility.h"
#include "Values.h"
#include <iomanip>
#include <string_view>

namespace FIX
{
namespace
{
/// text as it is written between the double quotes of an XML attribute.
std::string xmlAttribute(const std::string &text)
{
    std::string result;
    for (const char c : text)
    {
        switch (c)
        {
        case '&':
            result += "&amp;";
            break;
        case '<':
            result += "&lt;";
            break;
        case '"':
            result += "&quot;";
            break;
        default:
            result += c;
        }
    }
    return result;
}

/// text as it is written as the content of an XML element: a CDATA section, which ends at the first end marker. One
/// inside text is split over two sections, which a parser joins again (GHSA-pjpr-q275-wghx).
std::string xmlContent(const std::string &text)
{
    static constexpr std::string_view start = "<![CDATA[";
    static constexpr std::string_view end = "]]>";
    std::string result(start);
    std::string::size_type from = 0;
    for (std::string::size_type at = text.find(end); at != std::string::npos; at = text.find(end, from))
    {
        result.append(text, from, at + 2 - from).append(end).append(start);
        from = at + 2;
    }
    return result.append(text, from).append(end);
}
} // namespace

int const headerOrder[] = {FIELD::BeginString, FIELD::BodyLength, FIELD::MsgType};

std::unique_ptr<DataDictionary> Message::s_dataDictionary;

Message::Message() : m_validStructure(true), m_tag(0) {}

Message::Message(const message_order &headerOrder, const message_order &trailerOrder, const message_order &order)
    : FieldMap(order), m_header(headerOrder), m_trailer(trailerOrder), m_validStructure(true)
{
}

Message::Message(const std::string &string, bool validate) EXCEPT(InvalidMessage) : m_validStructure(true), m_tag(0)
{
    setString(string, validate);
}

Message::Message(const std::string &string, const DataDictionary &dataDictionary, bool validate) EXCEPT(InvalidMessage)
    : m_validStructure(true), m_tag(0)
{
    setString(string, validate, &dataDictionary, &dataDictionary);
}

Message::Message(const std::string &string, const DataDictionary &sessionDataDictionary,
                 const DataDictionary &applicationDataDictionary, bool validate) EXCEPT(InvalidMessage)
    : m_validStructure(true), m_tag(0)
{
    setString(string, validate, &sessionDataDictionary, &applicationDataDictionary);
}

Message::Message(const message_order &headerOrder, const message_order &trailerOrder, const message_order &order,
                 const std::string &string, const DataDictionary &dataDictionary, bool validate) EXCEPT(InvalidMessage)
    : FieldMap(order), m_header(headerOrder), m_trailer(trailerOrder), m_validStructure(true)
{
    setString(string, validate, &dataDictionary, &dataDictionary);
}

Message::Message(const message_order &headerOrder, const message_order &trailerOrder, const message_order &order,
                 const std::string &string, const DataDictionary &sessionDataDictionary,
                 const DataDictionary &applicationDataDictionary, bool validate) EXCEPT(InvalidMessage)
    : FieldMap(order), m_header(headerOrder), m_trailer(trailerOrder), m_validStructure(true)
{
    setStringHeader(string);
    if (isAdmin())
    {
        setString(string, validate, &sessionDataDictionary, &sessionDataDictionary);
    }
    else
    {
        setString(string, validate, &sessionDataDictionary, &applicationDataDictionary);
    }
}

Message::Message(const BeginString &beginString, const MsgType &msgType) : m_validStructure(true), m_tag(0)
{
    m_header.setField(beginString);
    m_header.setField(msgType);
}

Message::~Message() {}

bool Message::InitializeXML(const std::string &url)
{
    try
    {
        s_dataDictionary.reset(new DataDictionary(url));
        return true;
    }
    catch (ConfigError &)
    {
        return false;
    }
}

void Message::reverseRoute(const Header &header)
{
    // required routing tags
    BeginString beginString;
    SenderCompID senderCompID;
    TargetCompID targetCompID;

    m_header.removeField(beginString.getTag());
    m_header.removeField(senderCompID.getTag());
    m_header.removeField(targetCompID.getTag());

    if (header.getFieldIfSet(beginString))
    {
        if (beginString.getValue().size())
        {
            m_header.setField(beginString);
        }

        OnBehalfOfLocationID onBehalfOfLocationID;
        DeliverToLocationID deliverToLocationID;

        m_header.removeField(onBehalfOfLocationID.getTag());
        m_header.removeField(deliverToLocationID.getTag());

        if (beginString >= BeginString_FIX41)
        {
            if (header.getFieldIfSet(onBehalfOfLocationID))
            {
                if (onBehalfOfLocationID.getValue().size())
                {
                    m_header.setField(DeliverToLocationID(onBehalfOfLocationID));
                }
            }

            if (header.getFieldIfSet(deliverToLocationID))
            {
                if (deliverToLocationID.getValue().size())
                {
                    m_header.setField(OnBehalfOfLocationID(deliverToLocationID));
                }
            }
        }
    }

    if (header.getFieldIfSet(senderCompID))
    {
        if (senderCompID.getValue().size())
        {
            m_header.setField(TargetCompID(senderCompID));
        }
    }

    if (header.getFieldIfSet(targetCompID))
    {
        if (targetCompID.getValue().size())
        {
            m_header.setField(SenderCompID(targetCompID));
        }
    }

    // optional routing tags
    OnBehalfOfCompID onBehalfOfCompID;
    OnBehalfOfSubID onBehalfOfSubID;
    DeliverToCompID deliverToCompID;
    DeliverToSubID deliverToSubID;

    m_header.removeField(onBehalfOfCompID.getTag());
    m_header.removeField(onBehalfOfSubID.getTag());
    m_header.removeField(deliverToCompID.getTag());
    m_header.removeField(deliverToSubID.getTag());

    if (header.getFieldIfSet(onBehalfOfCompID))
    {
        if (onBehalfOfCompID.getValue().size())
        {
            m_header.setField(DeliverToCompID(onBehalfOfCompID));
        }
    }

    if (header.getFieldIfSet(onBehalfOfSubID))
    {
        if (onBehalfOfSubID.getValue().size())
        {
            m_header.setField(DeliverToSubID(onBehalfOfSubID));
        }
    }

    if (header.getFieldIfSet(deliverToCompID))
    {
        if (deliverToCompID.getValue().size())
        {
            m_header.setField(OnBehalfOfCompID(deliverToCompID));
        }
    }

    if (header.getFieldIfSet(deliverToSubID))
    {
        if (deliverToSubID.getValue().size())
        {
            m_header.setField(OnBehalfOfSubID(deliverToSubID));
        }
    }
}

std::string Message::toString(int beginStringField, int bodyLengthField, int checkSumField) const
{
    std::string str;
    toString(str, beginStringField, bodyLengthField, checkSumField);
    return str;
}

std::string &Message::toString(std::string &str, int beginStringField, int bodyLengthField, int checkSumField) const
{
    size_t length = bodyLength(beginStringField, bodyLengthField, checkSumField);
    m_header.setField(IntField(bodyLengthField, static_cast<int>(length)));
    m_trailer.setField(CheckSumField(checkSumField, checkSum(checkSumField)));

#if defined(_MSC_VER) && _MSC_VER < 1300
    str = "";
#else
    str.clear();
#endif

    /*small speculation about the space needed for FIX string*/
    str.reserve(length + 64);

    m_header.calculateString(str);
    FieldMap::calculateString(str);
    m_trailer.calculateString(str);

    return str;
}

std::string Message::toXML() const
{
    std::string str;
    toXML(str);
    return str;
}

std::string &Message::toXML(std::string &str) const
{
    std::stringstream stream;
    stream << "<message>" << std::endl
           << std::setw(2) << " " << "<header>" << std::endl
           << toXMLFields(getHeader(), 4) << std::setw(2) << " " << "</header>" << std::endl
           << std::setw(2) << " " << "<body>" << std::endl
           << toXMLFields(*this, 4) << std::setw(2) << " " << "</body>" << std::endl
           << std::setw(2) << " " << "<trailer>" << std::endl
           << toXMLFields(getTrailer(), 4) << std::setw(2) << " " << "</trailer>" << std::endl
           << "</message>";

    return str = stream.str();
}

std::string Message::toXMLFields(const FieldMap &fields, int space) const
{
    std::stringstream stream;
    std::string name;
    for (const FieldMap::value_type &field : fields)
    {
        int tag = field.getTag();
        std::string value = field.getString();

        stream << std::setw(space) << " " << "<field ";
        if (s_dataDictionary.get() && s_dataDictionary->getFieldName(tag, name))
        {
            stream << "name=\"" << xmlAttribute(name) << "\" ";
        }
        stream << "number=\"" << tag << "\"";
        if (s_dataDictionary.get() && s_dataDictionary->getValueName(tag, value, name))
        {
            stream << " enum=\"" << xmlAttribute(name) << "\"";
        }
        stream << ">";
        stream << xmlContent(value);
        stream << "</field>" << std::endl;
    }

    for (const FieldMap::g_value_type &group : fields.groups())
    {
        for (const FieldMap *groupFields : group.second)
        {
            stream << std::setw(space) << " " << "<group>" << std::endl
                   << toXMLFields(*groupFields, space + 2) << std::setw(space) << " " << "</group>" << std::endl;
        }
    }

    return stream.str();
}

void Message::setString(const std::string &string, bool doValidation, const DataDictionary *pSessionDataDictionary,
                        const DataDictionary *pApplicationDataDictionary) EXCEPT(InvalidMessage)
{
    clear();

    std::string::size_type pos = 0;
    int count = 0;

    FIX::MsgType msg;

    field_type type = header;

    int precedingTag = 0;

    while (pos < string.size())
    {
        FieldBase field =
            extractField(string, pos, pSessionDataDictionary, pApplicationDataDictionary, 0, precedingTag);
        precedingTag = field.getTag();
        if (count < 3 && headerOrder[count++] != field.getTag())
        {
            if (doValidation)
            {
                throw InvalidMessage("Header fields out of order");
            }
        }

        if (isHeaderField(field, pSessionDataDictionary))
        {
            if (type != header)
            {
                if (m_tag == 0)
                {
                    m_tag = field.getTag();
                }
                m_validStructure = false;
            }

            if (field.getTag() == FIELD::MsgType)
            {
                msg.setString(field.getString());
                if (isAdminMsgType(msg))
                {
                    pApplicationDataDictionary = pSessionDataDictionary;
                }
            }

            if (pSessionDataDictionary)
            {
                m_header.appendField(field);
                setGroup("_header_", field, string, pos, getHeader(), *pSessionDataDictionary);
            }
            else
            {
                m_header.appendField(std::move(field));
            }
        }
        else if (isTrailerField(field, pSessionDataDictionary))
        {
            type = trailer;
            if (pSessionDataDictionary)
            {
                m_trailer.appendField(field);
                setGroup("_trailer_", field, string, pos, getTrailer(), *pSessionDataDictionary);
            }
            else
            {
                m_trailer.appendField(std::move(field));
            }
        }
        else
        {
            if (type == trailer)
            {
                if (m_tag == 0)
                {
                    m_tag = field.getTag();
                }
                m_validStructure = false;
            }

            type = body;
            if (pApplicationDataDictionary)
            {
                appendField(field);
                setGroup(msg, field, string, pos, *this, *pApplicationDataDictionary);
            }
            else
            {
                appendField(std::move(field));
            }
        }
    }

    // sort fields
    m_header.sortFields();
    sortFields();
    m_trailer.sortFields();

    if (doValidation)
    {
        validate();
    }
}

void Message::setGroup(const std::string &msg, const FieldBase &field, const std::string &string,
                       std::string::size_type &pos, FieldMap &map, const DataDictionary &dataDictionary)
{
    int group = field.getTag();
    int delim;
    const DataDictionary *pDD = 0;
    if (!dataDictionary.getGroup(msg, group, delim, pDD))
    {
        return;
    }
    std::unique_ptr<Group> pGroup;
    int precedingTag = field.getTag();
    bool firstMember = true;
    int outOfOrderCandidate = 0;

    while (pos < string.size())
    {
        std::string::size_type oldPos = pos;
        FieldBase field = extractField(string, pos, &dataDictionary, &dataDictionary, pGroup.get(), precedingTag);
        precedingTag = field.getTag();
        // One lookup per member: this asked the dictionary up to three times for the same tag (#168).
        const bool groupField = pDD->isField(field.getTag());

        if (firstMember)
        {
            firstMember = false;

            // FIX requires the delimiter to open every group instance. A
            // different field here is only *provisionally* wrong, because two
            // unrelated faults look identical at this point: the delimiter may
            // appear later, which is genuinely out of order, or it may be
            // absent altogether, which is a missing required tag and is already
            // reported as one. Confirming below, when the delimiter actually
            // turns up, keeps them apart -- treating both as out of order broke
            // DataDictionaryTests/checkGroupRequiredFields, which sends a
            // NoOrders group with no ClOrdID at all and rightly expects
            // RequiredTagMissing.
            if (field.getTag() != delim && groupField)
            {
                outOfOrderCandidate = field.getTag();
            }
        }
        else if (outOfOrderCandidate != 0 && field.getTag() == delim)
        {
            // The delimiter exists after all, so the members really are out of
            // order. Without this the loop opens a group on the wrong field and
            // another on each delimiter it meets, and the inflated instance
            // count surfaces as RepeatingGroupCountMismatch naming the count
            // field -- misleading, because the count is right and the order is
            // not.
            if (m_outOfOrderGroupTag == 0)
            {
                m_outOfOrderGroupTag = outOfOrderCandidate;
            }
            outOfOrderCandidate = 0;
        }

        // Start a new group because...
        if ( // found delimiter
            (field.getTag() == delim) ||
            // no delimiter, but field belongs to group OR field already processed
            (groupField && (pGroup.get() == 0 || pGroup->isSetField(field.getTag()))))
        {
            if (pGroup.get())
            {
                map.addGroupPtr(group, pGroup.release(), false);
            }
            pGroup.reset(new Group(field.getTag(), delim, pDD->getOrderedFields()));
        }
        else if (!groupField)
        {
            if (pGroup.get())
            {
                map.addGroupPtr(group, pGroup.release(), false);
            }
            pos = oldPos;
            return;
        }

        if (!pGroup.get())
        {
            return;
        }
        pGroup->addField(field);
        setGroup(msg, field, string, pos, *pGroup, *pDD);
    }
}

bool Message::setStringHeader(const std::string &string)
{
    clear();

    std::string::size_type pos = 0;
    int count = 0;

    try
    {
        while (pos < string.size())
        {
            FieldBase field = extractField(string, pos);
            if (count < 3 && headerOrder[count++] != field.getTag())
            {
                return false;
            }

            if (isHeaderField(field))
            {
                m_header.appendField(field);
            }
            else
            {
                break;
            }
        }
    }
    catch (InvalidMessage &)
    {
        // What is no field is none of the header's, so the header ends here.
        if (count < 3)
        {
            return false;
        }
    }

    m_header.sortFields();
    return true;
}

bool Message::isHeaderField(int field)
{
    switch (field)
    {
    case FIELD::BeginString:
    case FIELD::BodyLength:
    case FIELD::MsgType:
    case FIELD::SenderCompID:
    case FIELD::TargetCompID:
    case FIELD::OnBehalfOfCompID:
    case FIELD::DeliverToCompID:
    case FIELD::SecureDataLen:
    case FIELD::MsgSeqNum:
    case FIELD::SenderSubID:
    case FIELD::SenderLocationID:
    case FIELD::TargetSubID:
    case FIELD::TargetLocationID:
    case FIELD::OnBehalfOfSubID:
    case FIELD::OnBehalfOfLocationID:
    case FIELD::DeliverToSubID:
    case FIELD::DeliverToLocationID:
    case FIELD::PossDupFlag:
    case FIELD::PossResend:
    case FIELD::SendingTime:
    case FIELD::OrigSendingTime:
    case FIELD::XmlDataLen:
    case FIELD::XmlData:
    case FIELD::MessageEncoding:
    case FIELD::LastMsgSeqNumProcessed:
    case FIELD::OnBehalfOfSendingTime:
    case FIELD::ApplVerID:
    case FIELD::CstmApplVerID:
    case FIELD::NoHops:
        return true;
    default:
        return false;
    };
}

bool Message::isHeaderField(const FieldBase &field, const DataDictionary *pD)
{
    return isHeaderField(field.getTag(), pD);
}

bool Message::isHeaderField(int field, const DataDictionary *pD)
{
    if (isHeaderField(field))
    {
        return true;
    }
    if (pD)
    {
        return pD->isHeaderField(field);
    }
    return false;
}

bool Message::isTrailerField(int field)
{
    switch (field)
    {
    case FIELD::SignatureLength:
    case FIELD::Signature:
    case FIELD::CheckSum:
        return true;
    default:
        return false;
    };
}

bool Message::isTrailerField(const FieldBase &field, const DataDictionary *pD)
{
    return isTrailerField(field.getTag(), pD);
}

bool Message::isTrailerField(int field, const DataDictionary *pD)
{
    if (isTrailerField(field))
    {
        return true;
    }
    if (pD)
    {
        return pD->isTrailerField(field);
    }
    return false;
}

SessionID Message::getSessionID(const std::string &qualifier) const EXCEPT(FieldNotFound)
{
    return SessionID(getHeader().getField<BeginString>(), getHeader().getField<SenderCompID>(),
                     getHeader().getField<TargetCompID>(), qualifier);
}

void Message::setSessionID(const SessionID &sessionID)
{
    getHeader().setField(sessionID.getBeginString());
    getHeader().setField(sessionID.getSenderCompID());
    getHeader().setField(sessionID.getTargetCompID());
}

void Message::validate() const
{
    try
    {
        const size_t expectedLength = FIELD_GET_REF(m_header, BodyLength);
        const size_t receivedLength = bodyLength() + static_cast<size_t>(m_embeddedSOHSkippedLength);

        if (expectedLength != receivedLength)
        {
            std::stringstream text;
            text << "Expected BodyLength=" << expectedLength << ", Received BodyLength=" << receivedLength;
            throw InvalidMessage(text.str());
        }

        const int expectedChecksum = FIELD_GET_REF(m_trailer, CheckSum);
        const int receivedChecksum = (checkSum() + m_embeddedSOHSkippedChecksum) % 256;

        if (expectedChecksum != receivedChecksum)
        {
            std::stringstream text;
            text << "Expected CheckSum=" << expectedChecksum << ", Received CheckSum=" << receivedChecksum;
            throw InvalidMessage(text.str());
        }
    }
    catch (FieldNotFound &e)
    {
        const std::string fieldName = (e.field == FIX::FIELD::BodyLength) ? "BodyLength" : "CheckSum";
        throw InvalidMessage(fieldName + std::string(" is missing"));
    }
    catch (IncorrectDataFormat &e)
    {
        const std::string fieldName = (e.field == FIX::FIELD::BodyLength) ? "BodyLength" : "CheckSum";
        throw InvalidMessage(fieldName + std::string(" has wrong format: ") + e.detail);
    }
}

FIX::FieldBase Message::extractField(const std::string &string, std::string::size_type &pos,
                                     const DataDictionary *pSessionDD /*= 0*/, const DataDictionary *pAppDD /*= 0*/,
                                     const Group *pGroup /*= 0*/, int precedingTag /*= 0*/)
{
    // The loop exists only for orphan tokens, which appear in malformed input
    // and nowhere else: a well-formed field returns on the first iteration, so
    // the common path pays nothing for the tolerance. An earlier version put
    // this in a wrapper function instead and cost 6.3% on the parse benchmarks
    // against 1.4% for this shape -- see the bisect in the commit message.
    for (;;)
    {
        std::string::const_iterator const tagStart = string.begin() + pos;
        std::string::const_iterator const strEnd = string.end();

        // The field ends at the next SOH. Finding it first bounds the '=' search
        // below: scanning to the end of the message instead lets one damaged
        // field borrow the '=' of a later one. For
        // "336=PRE-<SOH>OPEN<SOH>336=AFTER-HOURS" the orphan "OPEN" paired with
        // the '=' of the following 336 and produced the tag "OPEN\001336", which
        // failed the whole parse -- so a fault in the body was
        // indistinguishable from a garbled header, and the message was discarded
        // silently instead of rejected.
        //
        // Two find calls, not three. Detecting the orphan by searching the tag
        // for a SOH after locating the '=' scans fewer bytes but adds a third
        // call, and measured +11.3% on the parse benchmarks against +2.9% for
        // this shape: for ranges this short the call dominates the scan.
        std::string::const_iterator const fieldEnd = std::find(tagStart, strEnd, '\001');
        if (fieldEnd == strEnd) [[unlikely]]
        {
            throw InvalidMessage("SOH not found at end of field");
        }

        std::string::const_iterator const equalSign = std::find(tagStart, fieldEnd, '=');
        if (equalSign == fieldEnd) [[unlikely]]
        {
            // No '=' anywhere in this field, so it is not a field at all: it is what
            // was left of the previous one after an embedded SOH cut it short.
            if (m_embeddedSOHTag == 0)
            {
                // Only the first is kept: a Reject names one tag, and the first
                // truncated field is the one that explains the rest.
                m_embeddedSOHTag = precedingTag;
            }

            std::string::size_type const orphanEnd =
                static_cast<std::string::size_type>(std::distance(string.begin(), fieldEnd)) + 1;

            // These bytes were on the wire and counted toward the peer's BodyLength
            // and CheckSum, so validate() has to add them back or it rejects a
            // correctly framed message for the wrong reason.
            for (std::string::size_type i = pos; i < orphanEnd && i < string.size(); ++i)
            {
                m_embeddedSOHSkippedChecksum += static_cast<unsigned char>(string[i]);
            }
            m_embeddedSOHSkippedLength += static_cast<int>(orphanEnd - pos);

            pos = orphanEnd;
            if (pos >= string.size()) [[unlikely]]
            {
                // The orphan ran to the end, so there is no field to return and
                // nothing left to reject with: garbled after all.
                throw InvalidMessage("SOH not found at end of field");
            }
            continue;
        }
        int field = 0;
        if (!IntConvertor::convert(tagStart, equalSign, field)) [[unlikely]]
        {
            throw InvalidMessage(std::string("Field tag is invalid: ") + std::string(tagStart, equalSign));
        }
        // No [[assume(field > 0)]] here: "0=" converts successfully to tag 0, so the
        // assumption was false on input any peer can send, and the compiler was
        // entitled to elide the validator's own tag-0 handling on the strength of
        // it. The validator answers tag 0 with SessionRejectReason InvalidTagNumber,
        // which is the conformant reply and what test 2q expects.

        std::string::const_iterator const valueStart = equalSign + 1;

        // fieldEnd is the first SOH at or after tagStart and the '=' precedes it,
        // so it is also the first SOH after valueStart. Data fields recompute
        // this below from their length field, their values being allowed to
        // contain SOH.
        std::string::const_iterator soh = fieldEnd;

        if (IsDataField(field, pSessionDD, pAppDD)) [[unlikely]]
        {
            // Assume length field is 1 less.
            int lenField = field - 1;
            // Special case for Signature which violates above assumption.
            if (field == FIELD::Signature)
            {
                lenField = FIELD::SignatureLength;
            }

            // identify part of the message that should contain length field
            const FieldMap *location = pGroup;
            if (!location)
            {
                if (isHeaderField(lenField, pSessionDD))
                {
                    location = &m_header;
                }
                else if (isTrailerField(lenField, pSessionDD))
                {
                    location = &m_trailer;
                }
                else
                {
                    location = this;
                }
            }

            try
            {
                const FieldBase &fieldLength = location->reverse_find(lenField);
                int dataLen = IntConvertor::convert(fieldLength.getString());
                if (dataLen < 0 || valueStart + dataLen > string.end()) [[unlikely]]
                    throw InvalidMessage("RawDataLength exceeds message boundary");
                soh = valueStart + dataLen;
            }
            catch (FieldNotFound &)
            {
                throw InvalidMessage(std::string("Data length field ") + IntConvertor::convert(lenField) +
                                     std::string(" was not found for data field ") + IntConvertor::convert(field));
            }
            catch (FieldConvertError &e)
            {
                throw InvalidMessage(std::string("Unable to determine SOH for data field ") +
                                     IntConvertor::convert(field) + std::string(": ") + e.what());
            }
        }

        std::string::const_iterator const tagEnd = soh + 1;
#if defined(__SUNPRO_CC)
        std::distance(string.begin(), tagEnd, pos);
#else
        pos = std::distance(string.begin(), tagEnd);
#endif

        // A tag written other than as the encoder writes it would leave the field
        // with metrics that do not match what appendTo() emits, and every copy
        // of it would carry them into the messages it is set on. Keep the
        // field's metrics canonical; the difference was on the wire and counted
        // toward the peer's BodyLength and CheckSum, so validate() adds it back.
        if ((*tagStart == '0' && equalSign - tagStart > 1) || *tagStart == '-') [[unlikely]]
        {
            FieldBase canonical(field, std::string(valueStart, soh));
            const FieldBase received(field, valueStart, soh, tagStart, tagEnd);
            m_embeddedSOHSkippedLength += received.getLength() - canonical.getLength();
            m_embeddedSOHSkippedChecksum += received.getTotal() - canonical.getTotal();
            return canonical;
        }

        return FieldBase(field, valueStart, soh, tagStart, tagEnd);
    }
}

} // namespace FIX
