#include <gtest/gtest.h>
#include "soupbintcp.h"

TEST(SoupTests, ExtraData)
{
    std::vector<unsigned char> vec{0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    soupbintcp::debug_packet dbg;
    EXPECT_EQ(dbg.get_int(soupbintcp::debug_packet::PACKET_LENGTH), soupbintcp::DEBUG_PACKET_LEN - 2);
    dbg.set_message(vec);
    EXPECT_EQ(dbg.get_string(soupbintcp::debug_packet::PACKET_TYPE), "+");
    EXPECT_EQ(dbg.get_int(soupbintcp::debug_packet::PACKET_LENGTH), soupbintcp::DEBUG_PACKET_LEN + 8);
    char expected[] = {0, 0x0B, 43, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    const unsigned char* rec = dbg.get_record();
    for (int i = 0; i < 13; ++i)
        EXPECT_EQ(rec[i], expected[i]);
}

// a message with room for binary fields of every supported width
struct test_message : public soupbintcp::message<18>
{
    static constexpr soupbintcp::message_record ONE{3, 1, soupbintcp::message_record::field_type::INTEGER};
    static constexpr soupbintcp::message_record TWO{4, 2, soupbintcp::message_record::field_type::INTEGER};
    static constexpr soupbintcp::message_record FOUR{6, 4, soupbintcp::message_record::field_type::INTEGER};
    static constexpr soupbintcp::message_record EIGHT{10, 8, soupbintcp::message_record::field_type::INTEGER};
    test_message() : message('X') {}
};

TEST(SoupTests, IntegersAreBigEndianOnTheWire)
{
    test_message msg;
    msg.set_int(test_message::ONE, 0xAB);
    msg.set_int(test_message::TWO, 0x0102);
    msg.set_int(test_message::FOUR, 0x01020304);
    msg.set_int(test_message::EIGHT, 0x0102030405060708);
    const unsigned char expected[] = {
            0, 16, 'X', 0xAB, 0x01, 0x02, 0x01, 0x02, 0x03, 0x04, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
    const unsigned char* rec = msg.get_record();
    for (size_t i = 0; i < sizeof(expected); ++i)
        EXPECT_EQ(rec[i], expected[i]) << "byte " << i;
}

TEST(SoupTests, IntegersRoundTrip)
{
    test_message msg;
    msg.set_int(test_message::ONE, 0xAB);
    msg.set_int(test_message::TWO, 0xBEEF);
    msg.set_int(test_message::FOUR, 0xDEADBEEF);
    msg.set_int(test_message::EIGHT, 0x0123456789ABCDEF);
    EXPECT_EQ(msg.get_int(test_message::ONE), 0xAB);
    EXPECT_EQ(msg.get_int(test_message::TWO), 0xBEEF);
    EXPECT_EQ(msg.get_int(test_message::FOUR), 0xDEADBEEF);
    EXPECT_EQ(msg.get_int(test_message::EIGHT), 0x0123456789ABCDEF);
}

TEST(SoupTests, ParsedMessageTypeComesFromThirdByte)
{
    soupbintcp::login_accepted out;
    out.set_string(soupbintcp::login_accepted::SESSION, "SESSION1");
    out.set_int(soupbintcp::login_accepted::SEQUENCE_NUMBER, 42);
    std::vector<unsigned char> wire = out.get_record_as_vec();

    soupbintcp::login_accepted in(wire.data());
    EXPECT_EQ(in.message_type, 'A');
    EXPECT_EQ(in.get_string(soupbintcp::login_accepted::SESSION), "SESSION1");
    EXPECT_EQ(in.get_int(soupbintcp::login_accepted::SEQUENCE_NUMBER), 42);
    EXPECT_EQ(in.get_int(soupbintcp::login_accepted::PACKET_LENGTH), soupbintcp::LOGIN_ACCEPTED_LEN - 2);
}

TEST(SoupTests, IncomingHeaderLengthValidation)
{
    soupbintcp::incoming_message msg;
    unsigned char* d = msg.data();

    // length 0 cannot even hold the packet type
    d[0] = 0;
    d[1] = 0;
    d[2] = 'H';
    EXPECT_FALSE(msg.has_valid_length());
    EXPECT_EQ(msg.body_length(), 0u);

    // length 1 is just the packet type
    d[1] = 1;
    EXPECT_TRUE(msg.has_valid_length());
    EXPECT_EQ(msg.body_length(), 0u);

    // the largest possible length must still fit in the buffer
    d[0] = 0xFF;
    d[1] = 0xFF;
    EXPECT_TRUE(msg.has_valid_length());
    EXPECT_EQ(msg.body_length(), 0xFFFEu);
    EXPECT_LE(3 + msg.body_length(), soupbintcp::incoming_message::max_length);
}

TEST(SoupTests, UnknownPacketTypeIsRejected)
{
    soupbintcp::incoming_message msg;
    unsigned char* d = msg.data();
    d[0] = 0;
    d[1] = 1;
    d[2] = 'Q';
    EXPECT_FALSE(msg.decode_header());
    d[2] = 'H';
    EXPECT_TRUE(msg.decode_header());
}

TEST(SoupTests, ShortPacketFieldsReadAsEmpty)
{
    // a login accepted packet that stops right after its type byte
    const unsigned char wire[] = {0, 1, 'A'};
    soupbintcp::login_accepted msg(wire);
    EXPECT_EQ(msg.message_type, 'A');
    EXPECT_EQ(msg.get_string(soupbintcp::login_accepted::SESSION), "");
    EXPECT_EQ(msg.get_int(soupbintcp::login_accepted::SEQUENCE_NUMBER), 0);
    EXPECT_EQ(msg.get_raw_byte(100), 0);
    EXPECT_THROW(msg.set_string(soupbintcp::login_accepted::SESSION, "ABC"), std::out_of_range);
}

TEST(SoupTests, StringsAreTruncatedAndPadded)
{
    soupbintcp::login_request msg;
    msg.set_string(soupbintcp::login_request::USERNAME, "longusername");
    EXPECT_EQ(msg.get_string(soupbintcp::login_request::USERNAME), "longus");
    msg.set_string(soupbintcp::login_request::USERNAME, "ab");
    EXPECT_EQ(msg.get_string(soupbintcp::login_request::USERNAME), "ab");
    // the neighbouring field is untouched: still blank
    EXPECT_EQ(msg.get_raw_byte(soupbintcp::login_request::PASSWORD.offset), ' ');
}

TEST(SoupTests, MessagesCanBeCopied)
{
    soupbintcp::login_accepted original;
    original.set_string(soupbintcp::login_accepted::SESSION, "SESSION1");
    soupbintcp::login_accepted copy = original;
    original.set_string(soupbintcp::login_accepted::SESSION, "CHANGED");
    EXPECT_EQ(copy.get_string(soupbintcp::login_accepted::SESSION), "SESSION1");
    EXPECT_EQ(copy.get_record_as_vec().size(), (size_t)soupbintcp::LOGIN_ACCEPTED_LEN);
}

TEST(SoupTests, SetMessageCanShrink)
{
    soupbintcp::sequenced_data msg;
    msg.set_message({1, 2, 3, 4, 5});
    msg.set_message({9});
    EXPECT_EQ(msg.get_message(), std::vector<unsigned char>{9});
    EXPECT_EQ(msg.get_int(soupbintcp::sequenced_data::PACKET_LENGTH), 2);
}

TEST(SoupTests, SetMessageRejectsOversizedPayload)
{
    soupbintcp::sequenced_data msg;
    // a 16 bit length covers the type byte plus 65534 bytes of payload
    EXPECT_NO_THROW(msg.set_message(std::vector<unsigned char>(0xFFFE)));
    EXPECT_THROW(msg.set_message(std::vector<unsigned char>(0xFFFF)), std::length_error);
}

static std::string field_bytes(const std::vector<unsigned char>& wire, const soupbintcp::message_record& mr)
{
    return std::string(wire.begin() + mr.offset, wire.begin() + mr.offset + mr.length);
}

TEST(SoupTests, LoginRequestIsSpacePadded)
{
    soupbintcp::login_request msg;
    msg.set_string(soupbintcp::login_request::USERNAME, "ab");
    msg.set_string(soupbintcp::login_request::PASSWORD, "pw");
    msg.set_int(soupbintcp::login_request::REQUESTED_SEQUENCE_NUMBER, 5);
    auto wire = msg.get_record_as_vec();
    // spec 2.3.1: username and password padded on the right with spaces
    EXPECT_EQ(field_bytes(wire, soupbintcp::login_request::USERNAME), "ab    ");
    EXPECT_EQ(field_bytes(wire, soupbintcp::login_request::PASSWORD), "pw        ");
    // all blanks: the current session
    EXPECT_EQ(field_bytes(wire, soupbintcp::login_request::REQUESTED_SESSION), "          ");
    EXPECT_EQ(field_bytes(wire, soupbintcp::login_request::REQUESTED_SEQUENCE_NUMBER), "                   5");
    // a named session is padded like the one in Login Accepted
    msg.set_string(soupbintcp::login_request::REQUESTED_SESSION, "ABC");
    wire = msg.get_record_as_vec();
    EXPECT_EQ(field_bytes(wire, soupbintcp::login_request::REQUESTED_SESSION), "       ABC");
    // no NUL anywhere in the packet after the length
    EXPECT_EQ(std::count(wire.begin() + 2, wire.end(), 0), 0);
}

TEST(SoupTests, LoginAcceptedIsLeftPadded)
{
    soupbintcp::login_accepted msg;
    msg.set_string(soupbintcp::login_accepted::SESSION, "ABC");
    msg.set_int(soupbintcp::login_accepted::SEQUENCE_NUMBER, 42);
    auto wire = msg.get_record_as_vec();
    // spec 2.2.1: both fields left padded with spaces
    EXPECT_EQ(field_bytes(wire, soupbintcp::login_accepted::SESSION), "       ABC");
    EXPECT_EQ(field_bytes(wire, soupbintcp::login_accepted::SEQUENCE_NUMBER), "                  42");
    EXPECT_EQ(msg.get_string(soupbintcp::login_accepted::SESSION), "ABC");
}

TEST(SoupTests, NewPacketsHaveBlankFields)
{
    auto wire = soupbintcp::login_request().get_record_as_vec();
    EXPECT_EQ(std::count(wire.begin() + 2, wire.end(), 0), 0);
    wire = soupbintcp::login_accepted().get_record_as_vec();
    EXPECT_EQ(std::count(wire.begin() + 2, wire.end(), 0), 0);
}

TEST(SoupTests, NulPaddedFieldsStillRead)
{
    // a login request from a peer that pads with NULs instead of spaces
    soupbintcp::login_request out;
    auto wire = out.get_record_as_vec();
    auto put = [&wire](const soupbintcp::message_record& mr, const std::string& text) {
        std::fill(wire.begin() + mr.offset, wire.begin() + mr.offset + mr.length, 0);
        std::copy(text.begin(), text.end(), wire.begin() + mr.offset);
    };
    put(soupbintcp::login_request::USERNAME, "ab");
    put(soupbintcp::login_request::REQUESTED_SESSION, "ABC");
    soupbintcp::login_request in(wire.data());
    EXPECT_EQ(in.get_string(soupbintcp::login_request::USERNAME), "ab");
    EXPECT_EQ(in.get_string(soupbintcp::login_request::REQUESTED_SESSION), "ABC");
    EXPECT_EQ(in.get_string(soupbintcp::login_request::PASSWORD), "");
}

TEST(SoupTests, DebugPacketCarriesText)
{
    soupbintcp::debug_packet out("hello host");
    auto wire = out.get_record_as_vec();
    ASSERT_EQ(wire.size(), 13u);
    EXPECT_EQ(wire[0], 0);
    EXPECT_EQ(wire[1], 11); // the type byte plus 10 bytes of text
    EXPECT_EQ(wire[2], '+');
    soupbintcp::debug_packet in(wire.data());
    EXPECT_EQ(in.text(), "hello host");
    EXPECT_EQ(soupbintcp::debug_packet().text(), "");
    EXPECT_THROW(soupbintcp::debug_packet(std::string(0xFFFF, 'x')), std::length_error);
}
