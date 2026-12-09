#include <gtest/gtest.h>
#include "soupbintcp.h"

TEST(SoupTests, ExtraData)
{
    std::vector<unsigned char> vec{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    soupbintcp::debug_packet dbg;
    EXPECT_EQ(dbg.get_int(soupbintcp::debug_packet::PACKET_LENGTH), soupbintcp::DEBUG_PACKET_LEN - 2);
    dbg.set_message(vec);
    EXPECT_EQ(dbg.get_string(soupbintcp::debug_packet::PACKET_TYPE), "+");
    EXPECT_EQ(dbg.get_int(soupbintcp::debug_packet::PACKET_LENGTH), soupbintcp::DEBUG_PACKET_LEN + 8);
    char expected[] = {0, 0x0B, 43, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    const unsigned char* rec = dbg.get_record();
    for(int i = 0; i < 13; ++i)
        EXPECT_EQ( rec[i], expected[i] );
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
        0, 16, 'X',
        0xAB,
        0x01, 0x02,
        0x01, 0x02, 0x03, 0x04,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08 };
    const unsigned char* rec = msg.get_record();
    for(size_t i = 0; i < sizeof(expected); ++i)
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
    d[0] = 0; d[1] = 0; d[2] = 'H';
    EXPECT_FALSE(msg.has_valid_length());
    EXPECT_EQ(msg.body_length(), 0u);

    // length 1 is just the packet type
    d[1] = 1;
    EXPECT_TRUE(msg.has_valid_length());
    EXPECT_EQ(msg.body_length(), 0u);

    // the largest possible length must still fit in the buffer
    d[0] = 0xFF; d[1] = 0xFF;
    EXPECT_TRUE(msg.has_valid_length());
    EXPECT_EQ(msg.body_length(), 0xFFFEu);
    EXPECT_LE(3 + msg.body_length(), soupbintcp::incoming_message::max_length);
}

TEST(SoupTests, UnknownPacketTypeIsRejected)
{
    soupbintcp::incoming_message msg;
    unsigned char* d = msg.data();
    d[0] = 0; d[1] = 1; d[2] = 'Q';
    EXPECT_FALSE(msg.decode_header());
    d[2] = 'H';
    EXPECT_TRUE(msg.decode_header());
}
