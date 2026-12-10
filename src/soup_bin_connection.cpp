#include "soup_bin_connection.h"
#include "soupbintcp.h"
#include <algorithm>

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
    details.username = soupbin_trim(in.get_string(soupbintcp::login_request::USERNAME));
    details.password = soupbin_trim(in.get_string(soupbintcp::login_request::PASSWORD));
    details.requestedSession = soupbin_trim(in.get_string(soupbintcp::login_request::REQUESTED_SESSION));
    details.requestedSequenceNumber = in.get_int(soupbintcp::login_request::REQUESTED_SEQUENCE_NUMBER);
    parent->on_login(this, details);
}

void SoupBinConnection::accept_login(const std::string& session, uint64_t nextSequenceNumber)
{
    // the session is left padded with spaces
    std::stringstream ss;
    ss << std::right << std::setw(soupbintcp::login_accepted::SESSION.length) << session;
    soupbintcp::login_accepted msg;
    msg.set_string(soupbintcp::login_accepted::SESSION, ss.str());
    msg.set_int(soupbintcp::login_accepted::SEQUENCE_NUMBER, nextSequenceNumber);
    send(msg.get_record_as_vec());
}

void SoupBinConnection::reject_login(char reason)
{
    soupbintcp::login_rejected msg;
    msg.set_raw_byte(soupbintcp::login_rejected::REJECT_REASON_CODE.offset, reason);
    boost::asio::post(strand, [this, self = keep_alive(), wire = msg.get_record_as_vec()]() mutable {
        send_then_close(std::move(wire));
    });
}

void SoupBinConnection::end_session()
{
    soupbintcp::end_of_session msg;
    boost::asio::post(strand, [this, self = keep_alive(), wire = msg.get_record_as_vec()]() mutable {
        send_then_close(std::move(wire));
    });
}

void SoupBinConnection::logout()
{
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
            if (currentIncoming.decode_header() && currentIncoming.has_valid_length())
            {
                do_read_body();
            }
            else
            {
                close_socket();
            }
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
        // do_read_header already rejected unknown packet types
        switch (currentIncoming.data()[2])
        {
        // from server or client
        case ('+'): // debug packet
            on_debug(soupbintcp::debug_packet(currentIncoming.data()));
            break;
        // from server
        case ('A'): // login accepted
            on_login_accepted(soupbintcp::login_accepted(currentIncoming.data()));
            break;
        case ('J'): // login rejected, the server will close the connection
            on_login_rejected(soupbintcp::login_rejected(currentIncoming.data()));
            close_socket();
            break;
        case ('S'):
            on_sequenced_data(soupbintcp::sequenced_data(currentIncoming.data()));
            break;
        case ('H'): // heartbeat coming from server
            on_server_heartbeat(soupbintcp::server_heartbeat(currentIncoming.data()));
            break;
        case ('Z'): // server end of session
            on_end_of_session(soupbintcp::end_of_session(currentIncoming.data()));
            close_socket();
            break;
        // from client
        case ('L'): // login request
            on_login_request(soupbintcp::login_request(currentIncoming.data()));
            break;
        case ('U'):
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
        if (skt.is_open())
            do_read_header();
    }));
}

void SoupBinConnection::send_sequenced(uint64_t seqNo, const std::vector<unsigned char>& bytes)
{
    soupbintcp::sequenced_data msg;
    msg.set_message(bytes);
    boost::asio::post(strand, [this, self = keep_alive(), seqNo, bytes, wire = msg.get_record_as_vec()]() mutable {
        // stored for repeats
        messages.emplace(seqNo, bytes);
        queue_write(std::move(wire));
    });
}

void SoupBinConnection::send_sequenced(const std::vector<unsigned char>& bytes)
{
    send_sequenced(get_next_seq(), bytes);
}

void SoupBinConnection::send_unsequenced(const std::vector<unsigned char>& bytes)
{
    soupbintcp::unsequenced_data msg;
    msg.set_message(bytes);
    send(msg.get_record_as_vec());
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
    auto due = lastSent + heartbeatInterval;
    if (idleTimeout.count() > 0)
        due = std::min(due, lastReceived + idleTimeout);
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
    if (now - lastSent >= heartbeatInterval)
    {
        if (localIsServer)
            queue_write(soupbintcp::server_heartbeat().get_record_as_vec());
        else
            queue_write(soupbintcp::client_heartbeat().get_record_as_vec());
    }
    schedule_heartbeat();
}
