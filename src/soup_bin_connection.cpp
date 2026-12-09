#include "soup_bin_connection.h"
#include "soupbintcp.h"

SoupBinConnection::SoupBinConnection(boost::asio::ip::tcp::socket inSkt, MessageRepeater* parent)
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
    heartbeatTimer.emplace(this, 1000, Timer::get_time());
    if (localIsServer)
    {
        boost::asio::post(strand, [this]() { do_read_header(); });
        return;
    }
    try
    {
        boost::asio::ip::tcp::resolver resolver(io_context);
        auto endpoints = resolver.resolve(host, port);
        boost::asio::post(strand, [this, endpoints]() { do_connect(endpoints); });
        readerThread = std::thread([this]() { io_context.run(); });
    } 
    catch(const std::exception& e)
    {
        status = Status::DISCONNECTED;
    }
}

void SoupBinConnection::stop()
{
    // no more heartbeats, so nothing new is posted from the timer thread
    heartbeatTimer.reset();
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
    boost::asio::post(strand, [this]() { close_socket(); });
}

void SoupBinConnection::close_socket()
{
    status = Status::DISCONNECTED;
    boost::system::error_code ignored;
    if (skt.is_open())
        skt.close(ignored);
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
    std::string requestedSessionId = in.get_string(soupbintcp::login_request::REQUESTED_SESSION);
    if (requestedSessionId.empty())
    {
        std::stringstream ss;
        ss << std::right << std::setw(10) << "ABC";
        requestedSessionId = ss.str();
    }
    uint64_t requestedSeqNo = in.get_int(soupbintcp::login_request::REQUESTED_SEQUENCE_NUMBER); 
    soupbintcp::login_accepted msg;
    msg.set_int(soupbintcp::login_accepted::SEQUENCE_NUMBER, requestedSeqNo == 0 ? 1 : requestedSeqNo);
    msg.set_string(soupbintcp::login_accepted::SESSION, requestedSessionId);
    queue_write(msg.get_record_as_vec());
    // the server queues any replay, then starts sending new messages, so the order is preserved
    if (parent != nullptr)
        parent->repeat_from(this, requestedSeqNo);
}

void SoupBinConnection::do_connect(const boost::asio::ip::tcp::resolver::results_type& endpoints)
{
    boost::asio::async_connect(skt, endpoints, boost::asio::bind_executor(strand,
            [this](boost::system::error_code ec, boost::asio::ip::tcp::endpoint) {
        if (!ec)
        {
            status = Status::CONNECTED;
            // attempt login
            soupbintcp::login_request req;
            req.set_string(soupbintcp::login_request::USERNAME, username);
            req.set_string(soupbintcp::login_request::PASSWORD, password);
            req.set_int(soupbintcp::login_request::REQUESTED_SEQUENCE_NUMBER, nextSeq);
            req.set_string(soupbintcp::login_request::REQUESTED_SESSION, get_session_id());
            queue_write(req.get_record_as_vec());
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
    boost::asio::async_read(skt, boost::asio::buffer(currentIncoming.data(), 3), boost::asio::bind_executor(strand,
            [this](boost::system::error_code ec, std::size_t) {
                if (!ec)
                {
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
            boost::asio::bind_executor(strand, [this](boost::system::error_code ec, std::size_t) 
            {
                if (ec)
                {
                    close_socket();
                    return;
                }
                // do_read_header already rejected unknown packet types
                switch(currentIncoming.data()[2])
                {
                    // from server or client
                    case('+'): // debug packet
                        on_debug(soupbintcp::debug_packet(currentIncoming.data()));
                        break;
                    // from server
                    case('A'): // login accepted
                        on_login_accepted(soupbintcp::login_accepted(currentIncoming.data()));
                        break;
                    case('J'): // login rejected
                        on_login_rejected(soupbintcp::login_rejected(currentIncoming.data()));
                        break;
                    case('S'):
                        on_sequenced_data(soupbintcp::sequenced_data(currentIncoming.data()));
                        break;
                    case('H'): // heartbeat coming from server
                        on_server_heartbeat(soupbintcp::server_heartbeat(currentIncoming.data()));
                        break;
                    case('Z'): // server end of session
                        on_end_of_session(soupbintcp::end_of_session(currentIncoming.data()));
                        break;
                    // from client
                    case('L'): // login request
                        on_login_request(soupbintcp::login_request(currentIncoming.data()));
                        break;
                    case('U'):
                        on_unsequenced_data(soupbintcp::unsequenced_data(currentIncoming.data()));
                        break;
                    case('R'):
                        on_client_heartbeat(soupbintcp::client_heartbeat(currentIncoming.data()));
                        break;
                    case('O'):
                        on_logout_request(soupbintcp::logout_request(currentIncoming.data()));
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
    boost::asio::post(strand, [this, seqNo, bytes, wire = msg.get_record_as_vec()]() mutable {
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
    boost::asio::post(strand, [this, bytes]() mutable { queue_write(std::move(bytes)); });
}

void SoupBinConnection::queue_write(std::vector<unsigned char> bytes)
{
    if (!skt.is_open())
        return;
    bool write_in_progress = !write_msgs.empty();
    write_msgs.push_back(std::move(bytes));
    if (!write_in_progress)
        do_write();
}

void SoupBinConnection::do_write()
{
    boost::asio::async_write(skt, boost::asio::buffer(write_msgs.front()), boost::asio::bind_executor(strand,
            [this](boost::system::error_code ec, std::size_t /* length */) {
                if (!ec) {
                    write_msgs.pop_front();
                    if (!write_msgs.empty())
                        do_write();
                } else {
                    write_msgs.clear();
                    close_socket();
                }
            }));
}

uint64_t SoupBinConnection::get_next_seq(bool increment) 
{ 
    if(!increment)
        return nextSeq;
    return nextSeq++; 
}

void SoupBinConnection::OnTimer(uint64_t)
{
    // send heartbeat
    if (localIsServer)
    {
        soupbintcp::server_heartbeat hb;
        send(hb.get_record_as_vec());
    }
    else
    {
        soupbintcp::client_heartbeat hb;
        send(hb.get_record_as_vec());
    }
}
