#include "soup_bin_connection.h"
#include "soupbintcp.h"
#include <algorithm>
#include <cctype>
#include <stdexcept>

SoupBinConnection::SoupBinConnection(boost::asio::ip::tcp::socket inSkt, SoupBinConnectionOwner* parent)
        : localIsServer(true), skt(std::move(inSkt)), strand(boost::asio::make_strand(skt.get_executor())),
          parent(parent)
{
    status = Status::CONNECTED;
}

SoupBinConnection::SoupBinConnection(const std::string& url, const std::string& user, const std::string& pw,
        const std::string& sessionId, uint64_t nextSequenceNo)
        : username(user), password(pw), localIsServer(false), nextSeq(nextSequenceNo), skt(io_context),
          strand(boost::asio::make_strand(skt.get_executor())), host(url), port("80"), sessionId(sessionId)
{
    auto check_length = [](const std::string& value, const soupbintcp::message_record& field, const char* name) {
        if (value.size() > field.length)
            throw std::invalid_argument(std::string(name) + " is longer than its " + std::to_string(field.length) +
                                        " character field in the login request");
    };
    check_length(user, soupbintcp::login_request::USERNAME, "the username");
    check_length(pw, soupbintcp::login_request::PASSWORD, "the password");
    check_length(sessionId, soupbintcp::login_request::REQUESTED_SESSION, "the session id");
    size_t pos = url.find(":");
    if (pos != std::string::npos)
    {
        port = url.substr(pos + 1);
        host = url.substr(0, pos);
    }
}

SoupBinConnection::~SoupBinConnection()
{
    // a safety net only: by now the derived part of the object is gone, see stop()
    stop();
}

void SoupBinConnection::start()
{
    if (localIsServer)
    {
        boost::asio::post(strand, [this, self = keep_alive()]() {
            // the client is already connected, so the idle clock starts now
            lastSent = lastReceived = std::chrono::steady_clock::now();
            schedule_heartbeat();
            do_read_header();
        });
        return;
    }
    try
    {
        boost::asio::ip::tcp::resolver resolver(io_context);
        auto endpoints = resolver.resolve(host, port);
        boost::asio::post(strand, [this, self = keep_alive(), endpoints]() { do_connect(endpoints); });
        readerThread = std::thread([this]() { io_context.run(); });
    }
    catch (const std::exception& e)
    {
        status = Status::DISCONNECTED;
    }
}

void SoupBinConnection::stop_heartbeat()
{
    boost::asio::post(strand, [this, self = keep_alive()]() {
        heartbeatsStopped = true;
        heartbeatTimer.cancel();
    });
}

void SoupBinConnection::set_heartbeat_timing(
        std::chrono::milliseconds newHeartbeatInterval, std::chrono::milliseconds newIdleTimeout)
{
    heartbeatInterval = newHeartbeatInterval;
    idleTimeout = newIdleTimeout;
}

void SoupBinConnection::stop()
{
    if (readerThread.joinable())
    {
        // a client owns its io thread: stop it before touching the socket
        io_context.stop();
        readerThread.join();
    }
    // a server stops its io thread before stopping connections, so no handler can be running here
    close_socket();
}

void SoupBinConnection::close()
{
    boost::asio::post(strand, [this, self = keep_alive()]() { close_socket(); });
}

void SoupBinConnection::close_socket()
{
    status = Status::DISCONNECTED;
    heartbeatTimer.cancel();
    boost::system::error_code ignored;
    if (skt.is_open())
        skt.close(ignored);
    if (parent != nullptr && !closeReported.exchange(true))
        parent->on_closed(this);
}

std::string soupbin_trim(const std::string& in)
{
    const char* padding = " \0";
    const std::string whitespace(padding, 2);
    size_t first = in.find_first_not_of(whitespace);
    if (first == std::string::npos)
        return "";
    size_t last = in.find_last_not_of(whitespace);
    return in.substr(first, last - first + 1);
}

bool soupbin_iequals(const std::string& a, const std::string& b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) {
        return std::toupper(x) == std::toupper(y);
    });
}

std::string SoupBinConnection::get_session_id() const
{
    std::scoped_lock lock(sessionIdMutex);
    return sessionId;
}

void SoupBinConnection::set_session_id(const std::string& id)
{
    std::scoped_lock lock(sessionIdMutex);
    sessionId = id;
}

void SoupBinConnection::on_login_request(const soupbintcp::login_request& in)
{
    if (parent == nullptr)
    {
        reject_login('A');
        return;
    }
    LoginDetails details;
    // get_string strips the padding, spaces or NULs
    details.username = in.get_string(soupbintcp::login_request::USERNAME);
    details.password = in.get_string(soupbintcp::login_request::PASSWORD);
    details.requestedSession = in.get_string(soupbintcp::login_request::REQUESTED_SESSION);
    details.requestedSequenceNumber = in.get_int(soupbintcp::login_request::REQUESTED_SEQUENCE_NUMBER);
    parent->on_login(this, details);
}

void SoupBinConnection::require_side(bool server, const char* operation) const
{
    if (localIsServer != server)
        throw std::logic_error(
                std::string(operation) + (server ? " is only for" : " is not for") + " a server side connection");
}

void SoupBinConnection::accept_login(const std::string& session, uint64_t nextSequenceNumber)
{
    require_side(true, "accept_login");
    soupbintcp::login_accepted msg; // the field pads the session on the left, as the spec says
    msg.set_string(soupbintcp::login_accepted::SESSION, session);
    msg.set_int(soupbintcp::login_accepted::SEQUENCE_NUMBER, nextSequenceNumber);
    boost::asio::post(
            strand, [this, self = keep_alive(), session, nextSequenceNumber, wire = msg.get_record_as_vec()]() mutable {
        if (!skt.is_open())
            return;
        set_session_id(soupbin_trim(session));
        nextSeq = nextSequenceNumber;
        status = Status::LOGGED_IN;
        queue_write(std::move(wire));
        // heartbeats start now that the client is logged in
        schedule_heartbeat();
    });
}

void SoupBinConnection::reject_login(char reason)
{
    require_side(true, "reject_login");
    soupbintcp::login_rejected msg;
    msg.set_raw_byte(soupbintcp::login_rejected::REJECT_REASON_CODE.offset, reason);
    boost::asio::post(strand, [this, self = keep_alive(), wire = msg.get_record_as_vec()]() mutable {
        send_then_close(std::move(wire));
    });
}

void SoupBinConnection::end_session()
{
    require_side(true, "end_session");
    soupbintcp::end_of_session msg;
    boost::asio::post(strand, [this, self = keep_alive(), wire = msg.get_record_as_vec()]() mutable {
        send_then_close(std::move(wire));
    });
}

void SoupBinConnection::logout()
{
    require_side(false, "logout");
    soupbintcp::logout_request msg;
    send(msg.get_record_as_vec());
}

void SoupBinConnection::do_connect(const boost::asio::ip::tcp::resolver::results_type& endpoints)
{
    boost::asio::async_connect(skt, endpoints,
            boost::asio::bind_executor(
                    strand, [this, self = keep_alive()](boost::system::error_code ec, boost::asio::ip::tcp::endpoint) {
        if (!ec)
        {
            status = Status::CONNECTED;
            lastSent = lastReceived = std::chrono::steady_clock::now();
            // attempt login
            soupbintcp::login_request req;
            req.set_string(soupbintcp::login_request::USERNAME, username);
            req.set_string(soupbintcp::login_request::PASSWORD, password);
            req.set_int(soupbintcp::login_request::REQUESTED_SEQUENCE_NUMBER, nextSeq);
            req.set_string(soupbintcp::login_request::REQUESTED_SESSION, get_session_id());
            queue_write(req.get_record_as_vec());
            schedule_heartbeat();
            do_read_header();
        }
        else
        {
            close_socket();
        }
    }));
}

void SoupBinConnection::do_read_header()
{
    // read from network, placing first 3 bytes into buffer
    boost::asio::async_read(skt, boost::asio::buffer(currentIncoming.data(), 3),
            boost::asio::bind_executor(strand, [this, self = keep_alive()](boost::system::error_code ec, std::size_t) {
        if (!ec)
        {
            lastReceived = std::chrono::steady_clock::now();
            // an unknown packet type or impossible length means the stream
            // can no longer be trusted, so drop the connection
            char type = (char)currentIncoming.data()[2];
            if (!currentIncoming.decode_header())
                protocol_error(std::string("unknown packet type '") + type + "'");
            else if (!currentIncoming.has_valid_length())
                protocol_error("packet length of 0");
            // checked before the body is read, so a misbehaving peer is cut off at once
            else if (!packet_allowed(type))
                protocol_error(std::string("packet type '") + type + "' is not allowed " +
                               (localIsServer ? "from a client" : "from a server") +
                               (status == Status::LOGGED_IN ? " after login" : " before login"));
            else
                do_read_body();
        }
        else
        {
            close_socket();
        }
    }));
}

void SoupBinConnection::do_read_body()
{
    boost::asio::async_read(skt, boost::asio::buffer(currentIncoming.body(), currentIncoming.body_length()),
            boost::asio::bind_executor(strand, [this, self = keep_alive()](boost::system::error_code ec, std::size_t) {
        if (ec)
        {
            close_socket();
            return;
        }
        // user callbacks run from here: one that throws closes this connection, never the process
        try
        {
            dispatch();
        }
        catch (const std::exception& e)
        {
            callback_failed(e.what());
        }
        catch (...)
        {
            callback_failed("unknown exception");
        }
        if (skt.is_open())
            do_read_header();
    }));
}

void SoupBinConnection::dispatch()
{
    // do_read_header already rejected unknown packet types and packets from the wrong side
    switch (currentIncoming.data()[2])
    {
    // from server or client
    case ('+'): // debug packet
        on_debug(soupbintcp::debug_packet(currentIncoming.data()));
        break;
    // from server
    case ('A'): // login accepted
    {
        soupbintcp::login_accepted msg(currentIncoming.data());
        set_session_id(msg.get_string(soupbintcp::login_accepted::SESSION));
        nextSeq = msg.get_int(soupbintcp::login_accepted::SEQUENCE_NUMBER);
        status = Status::LOGGED_IN;
        // heartbeats start now that we are logged in
        schedule_heartbeat();
        on_login_accepted(msg);
        break;
    }
    case ('J'): // login rejected, the server will close the connection
        on_login_rejected(soupbintcp::login_rejected(currentIncoming.data()));
        close_socket();
        break;
    case ('S'): // each one takes the next sequence number, unsequenced data does not count
        on_sequenced_data(nextSeq++, soupbintcp::sequenced_data(currentIncoming.data()));
        break;
    case ('H'): // heartbeat coming from server
        on_server_heartbeat(soupbintcp::server_heartbeat(currentIncoming.data()));
        break;
    case ('Z'): // server end of session
        // that session is gone for good: the next login asks for the next session, from its start (spec 1.4)
        set_session_id("");
        nextSeq = 1;
        on_end_of_session(soupbintcp::end_of_session(currentIncoming.data()));
        close_socket();
        break;
    // from client
    case ('L'): // login request
        loginRequested = true;
        on_login_request(soupbintcp::login_request(currentIncoming.data()));
        break;
    case ('U'): // from either side
        on_unsequenced_data(soupbintcp::unsequenced_data(currentIncoming.data()));
        break;
    case ('R'):
        on_client_heartbeat(soupbintcp::client_heartbeat(currentIncoming.data()));
        break;
    case ('O'): // the server ends the session by closing the connection
        on_logout_request(soupbintcp::logout_request(currentIncoming.data()));
        close_socket();
        break;
    }
}

void SoupBinConnection::callback_failed(const std::string& what)
{
    try
    {
        on_callback_error(what);
    }
    catch (...)
    {
        // the hook failed as well: there is nobody left to tell
    }
    close_socket();
}

bool SoupBinConnection::packet_allowed(char type) const
{
    const bool loggedIn = status == Status::LOGGED_IN;
    if (localIsServer)
    {
        // the packets a client may send (spec 2.3), plus debug packets from either side (2.1)
        switch (type)
        {
        case '+': // debug
        case 'O': // logout, which closes the connection whenever it comes
        case 'R': // client heartbeat, tolerated before login although the spec only requires it after
            return true;
        case 'L': // login request, only one per connection
            return !loginRequested;
        case 'U': // only after Login Accepted (spec 1.2)
            return loggedIn;
        default: // A, J, S, H and Z are only ever sent by a server
            return false;
        }
    }
    // the packets a server may send (spec 2.2)
    switch (type)
    {
    case '+': // debug
    case 'H': // server heartbeat
        return true;
    case 'A': // the answer to our login, so only while waiting for one
    case 'J':
        return !loggedIn;
    case 'S': // data and the end of the session only follow Login Accepted
    case 'U':
    case 'Z':
        return loggedIn;
    default: // L, R and O are only ever sent by a client
        return false;
    }
}

void SoupBinConnection::protocol_error(const std::string& reason)
{
    try
    {
        on_protocol_error(reason);
    }
    catch (...)
    {
        // the connection is closing anyway
    }
    close_socket();
}

void SoupBinConnection::send_sequenced(uint64_t seqNo, const std::vector<unsigned char>& bytes)
{
    // only a server sends sequenced data (spec 1, 2.2.3)
    require_side(true, "send_sequenced");
    soupbintcp::sequenced_data msg;
    msg.set_message(bytes);
    boost::asio::post(strand, [this, self = keep_alive(), seqNo, wire = msg.get_record_as_vec()]() mutable {
        // not logged in yet (or any more): the server keeps the message, so a login can replay it
        if (status != Status::LOGGED_IN)
            return;
        nextSeq = seqNo + 1;
        queue_write(std::move(wire));
    });
}

void SoupBinConnection::send_sequenced(const std::vector<unsigned char>& bytes)
{
    require_side(true, "send_sequenced");
    send_sequenced(get_next_seq(), bytes);
}

bool SoupBinConnection::send_debug(const std::string& text)
{
    if (!is_connected())
        return false;
    send(soupbintcp::debug_packet(text).get_record_as_vec());
    return true;
}

bool SoupBinConnection::send_unsequenced(const std::vector<unsigned char>& bytes)
{
    // unsequenced data only flows after Login Accepted (spec 1.2)
    if (!is_logged_in())
        return false;
    soupbintcp::unsequenced_data msg;
    msg.set_message(bytes);
    boost::asio::post(strand, [this, self = keep_alive(), wire = msg.get_record_as_vec()]() mutable {
        // the connection may have closed since the check above
        if (status == Status::LOGGED_IN)
            queue_write(std::move(wire));
    });
    return true;
}

void SoupBinConnection::send(const std::vector<unsigned char>& bytes)
{
    boost::asio::post(strand, [this, self = keep_alive(), bytes]() mutable { queue_write(std::move(bytes)); });
}

void SoupBinConnection::send_then_close(std::vector<unsigned char> bytes)
{
    queue_write(std::move(bytes));
    closeAfterWrite = true;
    if (write_msgs.empty())
        close_socket();
}

void SoupBinConnection::queue_write(std::vector<unsigned char> bytes)
{
    if (!skt.is_open() || closeAfterWrite)
        return;
    bool write_in_progress = !write_msgs.empty();
    write_msgs.push_back(std::move(bytes));
    // anything sent counts as a sign of life, so the next heartbeat can wait
    lastSent = std::chrono::steady_clock::now();
    if (!write_in_progress)
        do_write();
}

void SoupBinConnection::do_write()
{
    boost::asio::async_write(skt, boost::asio::buffer(write_msgs.front()),
            boost::asio::bind_executor(
                    strand, [this, self = keep_alive()](boost::system::error_code ec, std::size_t /* length */) {
        if (!ec)
        {
            write_msgs.pop_front();
            if (!write_msgs.empty())
                do_write();
            else if (closeAfterWrite)
                close_socket();
        }
        else
        {
            // the write has completed, so its buffer can be released
            write_msgs.clear();
            close_socket();
        }
    }));
}

uint64_t SoupBinConnection::get_next_seq(bool increment)
{
    if (!increment)
        return nextSeq;
    return nextSeq++;
}

void SoupBinConnection::schedule_heartbeat()
{
    // once closing, nothing more is sent, so waking up for a heartbeat would spin
    if (heartbeatsStopped || closeAfterWrite || !skt.is_open())
        return;
    // heartbeats only flow once logged in, but an idle peer is dropped either way
    bool sendsHeartbeats = status == Status::LOGGED_IN;
    if (!sendsHeartbeats && idleTimeout.count() == 0)
        return; // nothing to wait for until the login is accepted, which schedules again
    auto due = std::chrono::steady_clock::time_point::max();
    if (sendsHeartbeats)
        due = lastSent + heartbeatInterval;
    if (idleTimeout.count() > 0)
        due = std::min(due, lastReceived + idleTimeout);
    // replaces any wait already pending, whose handler then sees operation_aborted
    heartbeatTimer.expires_at(due);
    heartbeatTimer.async_wait(
            boost::asio::bind_executor(strand, [this, self = keep_alive()](boost::system::error_code ec) {
        // cancelled by close_socket() or stop_heartbeat()
        if (ec != boost::asio::error::operation_aborted)
            on_heartbeat_timer();
    }));
}

void SoupBinConnection::on_heartbeat_timer()
{
    if (heartbeatsStopped || !skt.is_open())
        return;
    auto now = std::chrono::steady_clock::now();
    if (idleTimeout.count() > 0 && now - lastReceived >= idleTimeout)
    {
        // the other side has gone quiet: treat the connection as lost
        close_socket();
        return;
    }
    if (status == Status::LOGGED_IN && now - lastSent >= heartbeatInterval)
    {
        if (localIsServer)
            queue_write(soupbintcp::server_heartbeat().get_record_as_vec());
        else
            queue_write(soupbintcp::client_heartbeat().get_record_as_vec());
    }
    schedule_heartbeat();
}
