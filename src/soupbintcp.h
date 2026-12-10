#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib> // strtoll
#include <cstring> // memset
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace soupbintcp
{

struct message_record
{
    enum class field_type
    {
        ALPHA = 0,
        INTEGER = 1,
        NUMERIC = 2, // a number, but written in ASCII
    };
    // where the text of an ALPHA field sits; the rest of the field is spaces
    enum class alignment
    {
        LEFT = 0, // text first, padded on the right
        RIGHT = 1 // padded on the left, text last
    };
    uint8_t offset = 0;
    uint8_t length = 0;
    field_type type;
    alignment align = alignment::LEFT;
};

template<typename E>
constexpr typename std::underlying_type<E>::type to_underlying(E e) noexcept
{
    return static_cast<typename std::underlying_type<E>::type>(e);
}

/***
 * A SoupBinTCP packet: 2 bytes of big-endian length, 1 byte of type, then the fields.
 * Fields outside the packet (for instance in a short packet from the network) read as
 * 0 or "", and writing outside the packet throws std::out_of_range.
 * @tparam SIZE the length of the fixed part of the packet, including the 3 byte header
 */
template<unsigned int SIZE>
struct message
{
    static_assert(SIZE >= 3, "a packet has at least a length and a type");
    const char message_type = ' ';

    explicit message(char message_type) : message_type(message_type), record(SIZE, 0)
    {
        write_length();
        record[2] = message_type;
    }
    /***
     * Copy a packet from the network
     * @param in the packet, which must hold at least as many bytes as its length field says
     */
    explicit message(const unsigned char* in) : message_type((char)in[2])
    {
        size_t sz = ((size_t)in[0] << 8) | in[1];
        record.assign(in, in + sz + 2);
    }

    uint8_t get_raw_byte(size_t pos) const { return pos < record.size() ? record[pos] : 0; }
    void set_raw_byte(size_t pos, uint8_t in) { record.at(pos) = in; }

    int64_t get_int(const message_record& mr) const
    {
        if (mr.type == message_record::field_type::NUMERIC)
        {
            // get just the portion we want
            std::string val = get_string(mr);
            return strtoll(val.c_str(), nullptr, 10);
        }
        // binary integers are big-endian on the wire
        if (mr.length == 0 || mr.length > sizeof(uint64_t) || !fits(mr))
            return 0;
        uint64_t val = 0;
        for (uint8_t i = 0; i < mr.length; ++i)
            val = (val << 8) | record[mr.offset + i];
        return (int64_t)val;
    }
    void set_int(const message_record& mr, int64_t in)
    {
        check_fits(mr);
        if (mr.type == message_record::field_type::NUMERIC)
        {
            // turn the value into a right-justified string
            std::stringstream ss;
            ss << std::right << std::setw(mr.length) << std::to_string(in);
            std::string str = ss.str();
            std::copy_n(str.begin(), std::min<size_t>(str.size(), mr.length), record.begin() + mr.offset);
            return;
        }
        // binary integers are big-endian on the wire
        if (mr.length == 0 || mr.length > sizeof(uint64_t))
            return;
        uint64_t val = (uint64_t)in;
        for (uint8_t i = 0; i < mr.length; ++i)
            record[mr.offset + mr.length - 1 - i] = (unsigned char)(val >> (8 * i));
    }
    /***
     * Copy text into a field, padded with spaces on the side the field's alignment says (spec 1.5:
     * character fields are ASCII). Text longer than the field is cut off.
     */
    void set_string(const message_record& mr, const std::string& in)
    {
        check_fits(mr);
        size_t len = std::min<size_t>(in.size(), mr.length);
        auto field = record.begin() + mr.offset;
        std::fill(field, field + mr.length, ' ');
        auto start = mr.align == message_record::alignment::RIGHT ? field + (mr.length - len) : field;
        std::copy_n(in.begin(), len, start);
    }
    /***
     * @returns the text of a field without its padding. Both spaces and NULs count as padding,
     * so a field from a peer that pads with NULs reads the same.
     */
    std::string get_string(const message_record& mr) const
    {
        if (!fits(mr))
            return "";
        auto first = record.begin() + mr.offset;
        auto last = first + mr.length;
        auto is_padding = [](unsigned char c) { return c == ' ' || c == 0; };
        while (first != last && is_padding(*first))
            ++first;
        while (last != first && is_padding(*(last - 1)))
            --last;
        return std::string(first, last);
    }
    /***
     * Replace the variable length data that follows the fixed fields
     * @param data the payload, the whole packet must fit a 16 bit length
     */
    void set_message(const std::vector<unsigned char>& data)
    {
        if (SIZE - 2 + data.size() > 0xFFFF)
            throw std::length_error("SoupBinTCP packet too long");
        record.resize(SIZE);
        record.insert(record.end(), data.begin(), data.end());
        write_length();
    }
    std::vector<unsigned char> get_message() const
    {
        if (record.size() <= SIZE)
            return {};
        return std::vector<unsigned char>(record.begin() + SIZE, record.end());
    }
    std::vector<unsigned char> get_record_as_vec() const { return record; }
    const unsigned char* get_record() const { return record.data(); }

    protected:
    bool fits(const message_record& mr) const { return (size_t)mr.offset + mr.length <= record.size(); }
    void check_fits(const message_record& mr) const
    {
        if (!fits(mr))
            throw std::out_of_range("field is outside the SoupBinTCP packet");
    }
    /***
     * Write the packet length (everything after the 2 length bytes) big-endian into the record
     */
    void write_length()
    {
        size_t len = record.size() - 2;
        record[0] = (unsigned char)(len >> 8);
        record[1] = (unsigned char)len;
    }
    std::vector<unsigned char> record;
};

/***
 * A temporary storage area for an incoming message
 */
struct incoming_message
{
    incoming_message() { clean(); }
    bool decode_header()
    {
        switch (buffer[2])
        {
        case ('+'):
        case ('A'):
        case ('J'):
        case ('S'): // sequenced_data
        case ('H'):
        case ('Z'):
        case ('L'):
        case ('U'): // unsequenced
        case ('R'):
        case ('O'):
            return true;
        }
        return false;
    }
    unsigned char* data() { return &buffer[0]; }
    unsigned char* body() { return &buffer[3]; }
    /***
     * @returns the length field of the header (the number of bytes following the 2 byte length)
     */
    size_t packet_length() const { return ((size_t)buffer[0] << 8) | buffer[1]; }
    /***
     * The length must at least cover the packet type byte. Any 16 bit length
     * fits in the buffer, which is sized for the largest possible packet.
     * @returns true if the length in the header can be read safely
     */
    bool has_valid_length() const { return packet_length() >= 1; }
    /***
     * @returns the number of bytes after the 3 byte header, or 0 if the length is invalid
     */
    size_t body_length() const { return has_valid_length() ? packet_length() - 1 : 0; }
    void clean() { memset(&buffer[0], 0, max_length); }

    // 2 bytes of length plus the largest value a 16 bit length can hold
    static constexpr size_t max_length = 2 + 0xFFFF;

    private:
    unsigned char buffer[max_length];
};

const static uint8_t DEBUG_PACKET_LEN = 3;
struct debug_packet : public message<DEBUG_PACKET_LEN>
{
    static constexpr message_record PACKET_LENGTH{0, 2, message_record::field_type::INTEGER};
    static constexpr message_record PACKET_TYPE{2, 1, message_record::field_type::ALPHA};

    debug_packet() : message('+') {}
    debug_packet(const unsigned char* in) : message(in) {}
    /***
     * @param text free form, human readable text (spec 2.1)
     * @throws std::length_error if it does not fit a packet
     */
    explicit debug_packet(const std::string& text) : message('+')
    {
        set_message(std::vector<unsigned char>(text.begin(), text.end()));
    }
    std::string text() const
    {
        auto bytes = get_message();
        return std::string(bytes.begin(), bytes.end());
    }
};

/*****
 * Outgoing messages (to NASDAQ)
 */

const static uint8_t LOGIN_ACCEPTED_LEN = 33;
struct login_accepted : public message<LOGIN_ACCEPTED_LEN>
{
    static constexpr message_record PACKET_LENGTH{0, 2, message_record::field_type::INTEGER};
    static constexpr message_record PACKET_TYPE{2, 1, message_record::field_type::ALPHA};
    // spec 2.2.1: both left padded with spaces
    static constexpr message_record SESSION{3, 10, message_record::field_type::ALPHA, message_record::alignment::RIGHT};
    static constexpr message_record SEQUENCE_NUMBER{13, 20, message_record::field_type::NUMERIC};

    login_accepted() : message('A')
    {
        set_string(SESSION, "");
        set_int(SEQUENCE_NUMBER, 0);
    }
    login_accepted(const unsigned char* in) : message(in) {}
};

const static uint8_t LOGIN_REJECTED_LEN = 4;
struct login_rejected : public message<LOGIN_REJECTED_LEN>
{
    static constexpr message_record PACKET_LENGTH{0, 2, message_record::field_type::INTEGER};
    static constexpr message_record PACKET_TYPE{2, 1, message_record::field_type::ALPHA};
    // A (authorization) or S (session not available)
    static constexpr message_record REJECT_REASON_CODE{3, 1, message_record::field_type::ALPHA};

    login_rejected() : message('J') {}
    login_rejected(const unsigned char* in) : message(in) {}
};

const static uint8_t SEQUENCED_DATA_LEN = 3;
struct sequenced_data : public message<SEQUENCED_DATA_LEN>
{
    static constexpr message_record PACKET_LENGTH{0, 2, message_record::field_type::INTEGER};
    static constexpr message_record PACKET_TYPE{2, 1, message_record::field_type::ALPHA};

    sequenced_data() : message('S') {}
    sequenced_data(const unsigned char* in) : message(in) {}
};

const static uint8_t SERVER_HEARTBEAT_LEN = 3;
struct server_heartbeat : public message<SERVER_HEARTBEAT_LEN>
{
    static constexpr message_record PACKET_LENGTH{0, 2, message_record::field_type::INTEGER};
    static constexpr message_record PACKET_TYPE{2, 1, message_record::field_type::ALPHA};

    server_heartbeat() : message('H') {}
    server_heartbeat(const unsigned char* in) : message(in) {}
};

const static uint8_t END_OF_SESSION_LEN = 3;
struct end_of_session : public message<END_OF_SESSION_LEN>
{
    static constexpr message_record PACKET_LENGTH{0, 2, message_record::field_type::INTEGER};
    static constexpr message_record PACKET_TYPE{2, 1, message_record::field_type::ALPHA};

    end_of_session() : message('Z') {}
    end_of_session(const unsigned char* in) : message(in) {}
};

/****
 * Client packets
 */

const static uint8_t LOGIN_REQUEST_LEN = 49;
struct login_request : public message<LOGIN_REQUEST_LEN>
{
    static constexpr message_record PACKET_LENGTH{0, 2, message_record::field_type::INTEGER};
    static constexpr message_record PACKET_TYPE{2, 1, message_record::field_type::ALPHA};
    // spec 2.3.1: padded on the right with spaces
    static constexpr message_record USERNAME{3, 6, message_record::field_type::ALPHA};
    static constexpr message_record PASSWORD{9, 10, message_record::field_type::ALPHA};
    // all blanks for the current session. The spec does not say which side to pad, so it is padded
    // like the session in Login Accepted, and a client sends back the session as the server gave it.
    static constexpr message_record REQUESTED_SESSION{
            19, 10, message_record::field_type::ALPHA, message_record::alignment::RIGHT};
    static constexpr message_record REQUESTED_SEQUENCE_NUMBER{29, 20, message_record::field_type::NUMERIC};

    login_request() : message('L')
    {
        set_string(USERNAME, "");
        set_string(PASSWORD, "");
        set_string(REQUESTED_SESSION, "");
        set_int(REQUESTED_SEQUENCE_NUMBER, 0);
    }
    login_request(const unsigned char* in) : message(in) {}
};

const static uint8_t UNSEQUENCED_DATA_LEN = 3;
struct unsequenced_data : public message<UNSEQUENCED_DATA_LEN>
{
    static constexpr message_record PACKET_LENGTH{0, 2, message_record::field_type::INTEGER};
    static constexpr message_record PACKET_TYPE{2, 1, message_record::field_type::ALPHA};

    unsequenced_data() : message('U') {}
    unsequenced_data(const unsigned char* in) : message(in) {}
};

const static uint8_t CLIENT_HEARTBEAT_LEN = 3;
struct client_heartbeat : public message<CLIENT_HEARTBEAT_LEN>
{
    static constexpr message_record PACKET_LENGTH{0, 2, message_record::field_type::INTEGER};
    static constexpr message_record PACKET_TYPE{2, 1, message_record::field_type::ALPHA};

    client_heartbeat() : message('R') {}
    client_heartbeat(const unsigned char* in) : message(in) {}
};

const static uint8_t LOGOUT_REQUEST_LEN = 3;
struct logout_request : public message<LOGOUT_REQUEST_LEN>
{
    static constexpr message_record PACKET_LENGTH{0, 2, message_record::field_type::INTEGER};
    static constexpr message_record PACKET_TYPE{2, 1, message_record::field_type::ALPHA};

    logout_request() : message('O') {}
    logout_request(const unsigned char* in) : message(in) {}
};

} // end namespace soupbintcp
