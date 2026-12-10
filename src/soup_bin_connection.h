#pragma once
#include "soupbintcp.h"
#include <chrono>
#include <vector>
#include <unordered_map>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <boost/asio.hpp>

class SoupBinConnection;

/***
 * The fields of a login request, with padding removed
 */
struct LoginDetails
{
    // as the client sent them, without padding. Compare them without regard to case (spec 2.3.1).
    std::string username;
    std::string password;
    std::string requestedSession;         // empty means the current session
    uint64_t requestedSequenceNumber = 0; // 0 means start with the next message generated
};

/***
 * What a server side connection reports to the server that accepted it.
 * Both methods are called on the connection's strand.
 */
class SoupBinConnectionOwner
{
    public:
    virtual ~SoupBinConnectionOwner() = default;
    /***
     * A client asked to log in. The owner must answer with accept_login() or reject_login().
     */
    virtual void on_login(SoupBinConnection* conn, const LoginDetails& details) = 0;
    /***
     * The connection's socket has closed. Called once per connection.
     */
    virtual void on_closed(SoupBinConnection* conn) = 0;
};

// the previous name, kept so existing connection classes still compile
using MessageRepeater = SoupBinConnectionOwner;

/***
 * Represents a connected client or server
 *
 * Threading: every socket operation and every on_* callback runs on this connection's strand.
 * The public send methods may be called from any thread; they post their work to the strand.
 *
 * Heartbeats: a heartbeat goes out after one second with nothing sent, and the connection
 * closes after fifteen seconds with nothing received (see set_heartbeat_timing()).
 *
 * Lifetime: nothing runs until start() is called, and stop() must be called before a derived
 * class is destroyed, because a client starts a thread that calls virtual functions. SoupBinServer
 * does this for the connections it accepts, and SoupBinClient does it for a client connection.
 * A server side connection is owned by a shared_ptr, and its pending handlers keep it alive,
 * so the server can drop it as soon as it closes.
*/
class SoupBinConnection : public std::enable_shared_from_this<SoupBinConnection>
{
    public:
    enum class Status
    {
        CONNECTING,  // the client is opening the socket
        CONNECTED,   // the socket is open, the login has not been accepted yet
        LOGGED_IN,   // the login was accepted, sequenced data and heartbeats flow
        DISCONNECTED // the socket is closed
    };

    /***
     * Create connection to a server from a client
     * @param url the server, as host:port
     * @param username the account to connect as, at most 6 characters
     * @param password the credentials, at most 10 characters
     * @param sessionId the session to log in to, at most 10 characters, or "" for the current one
     * @param nextSequenceNo the first sequenced message wanted. The default, 1, replays the whole
     * session, the spec's usual first login (1.2); 0 starts with the next message the server sends.
     * @throws std::invalid_argument if a field is too long to send: it would be cut off, and the
     * server would see a different login
     */
    SoupBinConnection(const std::string& url, const std::string& username, const std::string& password,
            const std::string& sessionId = "", uint64_t nextSequenceNo = 1);
    /***
     * A connection from a client (this ctor used by a server).
     * The server must stop its io_context before stopping or destroying the connection.
     * @param skt the socket of the connection
     * @param owner the server that accepted the connection
     */
    SoupBinConnection(boost::asio::ip::tcp::socket skt, SoupBinConnectionOwner* owner);

    virtual ~SoupBinConnection();
    SoupBinConnection(const SoupBinConnection&) = delete;
    SoupBinConnection& operator=(const SoupBinConnection&) = delete;

    /****
     * @brief begin connecting (client) or reading (server). Heartbeats start once connected.
     * Call once, after the object is fully constructed.
     */
    void start();

    /****
     * @brief stop the io thread (client), then close the socket.
     * Call before the most derived object is destroyed. Safe to call more than once.
     * For a server side connection, the server's io thread must already be stopped.
     */
    void stop();

    /****
     * @brief stop sending heartbeats and stop checking for an idle peer. Safe to call from any thread.
     */
    void stop_heartbeat();

    /***
     * (server side) send a sequenced message. The server keeps its own copy for replay, so a message
     * sent while the client is not logged in is dropped here and can be replayed later.
     * @param seqNo the message's sequence number; the connection's next sequence number becomes seqNo + 1
     * @param bytes the data
     * @throws std::logic_error on a client connection: only a server sends sequenced data
    */
    virtual void send_sequenced(uint64_t seqNo, const std::vector<unsigned char>& bytes);

    /****
     * (server side) send a message, use the next sequence number
     * @param bytes the message
     * @throws std::logic_error on a client connection
    */
    virtual void send_sequenced(const std::vector<unsigned char>& bytes);

    /*****
     * @brief send an unsequenced message. Delivery is best effort (spec 2.2.4): it is lost if the
     * connection drops before it is written.
     * @param bytes the message
     * @returns false, and sends nothing, if the login has not been accepted
    */
    bool send_unsequenced(const std::vector<unsigned char>& bytes);

    /*****
     * @brief send a debug packet: human readable text the other side's software ignores (spec 2.1).
     * Either side may send one at any time, before or after login.
     * @param text the text
     * @returns false, and sends nothing, if the socket is not open
     * @throws std::length_error if the text does not fit a packet
    */
    bool send_debug(const std::string& text);

    /****
     * @brief (server side) tell the client its login worked
     * @param session the session id
     * @param nextSequenceNumber the sequence number of the next sequenced message the client will receive
     * @throws std::logic_error on a client connection (as do reject_login and end_session)
     */
    void accept_login(const std::string& session, uint64_t nextSequenceNumber);

    /****
     * @brief (server side) refuse the login, then close once the reply is sent
     * @param reason 'A' not authorized, or 'S' session not available
     */
    void reject_login(char reason);

    /****
     * @brief (server side) send an end of session packet, then close once it is sent
     */
    void end_session();

    /****
     * @brief (client side) ask the server to log out. The server then closes the connection.
     * @throws std::logic_error on a server side connection
     */
    void logout();

    /***
     * A client counts the sequenced messages it receives, starting from the number in Login Accepted.
     * To resume after a disconnect, log in again with get_session_id() and this number.
     * @returns the sequence number of the next sequenced message to be received (client) or sent (server)
    */
    uint64_t next_sequence_number() const { return nextSeq; }

    /*****
     * @returns the session id, without padding: the one requested until a login is accepted, then the server's
    */
    std::string get_session_id() const;

    /****
     * @brief close the connection. Safe to call from any thread.
     */
    void close();

    /***
     * @returns true while the socket is open, whether or not the login has been accepted
     */
    bool is_connected() const
    {
        Status s = status;
        return s == Status::CONNECTED || s == Status::LOGGED_IN;
    }
    /***
     * @returns true once the login has been accepted, until the connection closes
     */
    bool is_logged_in() const { return status == Status::LOGGED_IN; }

    public:
    std::atomic<Status> status = Status::CONNECTING;

    protected:
    // These are called on the strand when messages come in. The connection updates its own state
    // (status, session, sequence number) before calling them, so overrides need not call the base.
    // On End of Session the session is cleared and the next sequence number reset to 1, ready to
    // log in to the next session.
    // After a login rejected, logout request or end of session the connection closes itself.
    virtual void on_debug(const soupbintcp::debug_packet&) {}
    virtual void on_login_accepted(const soupbintcp::login_accepted&) {}
    virtual void on_login_rejected(const soupbintcp::login_rejected&) {}
    /***
     * @param sequenceNumber the message's sequence number, counted from the one in Login Accepted
     */
    virtual void on_sequenced_data(uint64_t /* sequenceNumber */, const soupbintcp::sequenced_data&) {}
    virtual void on_unsequenced_data(const soupbintcp::unsequenced_data&) {}
    // by default passes the request to the owner (the server) to accept or reject
    virtual void on_login_request(const soupbintcp::login_request& in);
    virtual void on_logout_request(const soupbintcp::logout_request&) {}
    virtual void on_server_heartbeat(const soupbintcp::server_heartbeat&) {}
    virtual void on_client_heartbeat(const soupbintcp::client_heartbeat&) {}
    virtual void on_end_of_session(const soupbintcp::end_of_session&) {}
    /***
     * The other side broke the protocol: an unknown packet type, a bad length, a packet only this side
     * may send, or a packet in the wrong state (e.g. data before login). The connection closes next.
     * @param reason what was wrong, for logging
     */
    virtual void on_protocol_error(const std::string& /* reason */) {}
    /***
     * One of this connection's on_* callbacks threw. The connection closes next; the process carries on.
     * An exception thrown from here (or from on_protocol_error) is ignored.
     * @param what the exception's what(), or "unknown exception"
     */
    virtual void on_callback_error(const std::string& /* what */) {}
    void set_session_id(const std::string& id);
    /***
     * @param increment true to move on to the following number
     * @returns the next sequence number, as it was before any increment
    */
    uint64_t get_next_seq(bool increment = true);
    /***
     * Change the heartbeat timing. Call it from the derived class's constructor, before start().
     * @param heartbeatInterval send a heartbeat after this long with nothing sent (default 1 s)
     * @param idleTimeout close the connection after this long with nothing received (default 15 s), 0 never closes
     */
    void set_heartbeat_timing(std::chrono::milliseconds heartbeatInterval, std::chrono::milliseconds idleTimeout);
    void send(const std::vector<unsigned char>& bytes);
    /***
     * @returns a pointer that keeps this alive while a handler is pending, or nullptr
     * if this connection is not owned by a shared_ptr (a client, which stop() protects)
     */
    std::shared_ptr<SoupBinConnection> keep_alive() { return weak_from_this().lock(); }

    // boost asio, all called on the strand
    void do_connect(const boost::asio::ip::tcp::resolver::results_type& endpoints);
    void do_read_header();
    void do_read_body();
    void do_write();
    void queue_write(std::vector<unsigned char> bytes);
    void send_then_close(std::vector<unsigned char> bytes);
    void close_socket();
    void schedule_heartbeat();
    /***
     * @returns true if the other side may send this packet type in the connection's current state
     */
    bool packet_allowed(char type) const;
    void dispatch(); // hand the packet in currentIncoming to its on_* callback
    void callback_failed(const std::string& what);
    void protocol_error(const std::string& reason);
    /***
     * @throws std::logic_error if this connection is not on the given side
     */
    void require_side(bool server, const char* operation) const;
    void on_heartbeat_timer();

    protected:
    const std::string username;
    const std::string password;
    const bool localIsServer = false;
    std::atomic<uint64_t> nextSeq = 0;  // written on the strand, read from anywhere
    boost::asio::io_context io_context; // only used by clients, servers share theirs
    boost::asio::ip::tcp::socket skt;
    boost::asio::strand<boost::asio::any_io_executor> strand;
    std::thread readerThread;
    std::deque<std::vector<unsigned char>> write_msgs; // only touched on the strand
    bool closeAfterWrite = false;                      // only touched on the strand
    bool loginRequested = false;                       // server side: a login request has arrived, on the strand
    soupbintcp::incoming_message currentIncoming;      // only touched on the strand
    SoupBinConnectionOwner* parent = nullptr;

    private:
    std::string host; // client only
    std::string port; // client only
    std::atomic<bool> closeReported = false;
    mutable std::mutex sessionIdMutex;
    std::string sessionId;
    // heartbeat state, only touched on the strand (set_heartbeat_timing runs before start)
    std::chrono::milliseconds heartbeatInterval{1000};
    std::chrono::milliseconds idleTimeout{15000};
    std::chrono::steady_clock::time_point lastSent;
    std::chrono::steady_clock::time_point lastReceived;
    bool heartbeatsStopped = false;
    // wakes up when the next heartbeat or idle check is due, declared after the socket it shares an executor with
    boost::asio::steady_timer heartbeatTimer{skt.get_executor()};
};

/***
 * @returns the text with leading and trailing spaces and NULs removed
 */
std::string soupbin_trim(const std::string& in);

/***
 * Compare without regard to case, as the spec requires for usernames and passwords (2.3.1)
 * @returns true if the strings are equal ignoring ASCII case
 */
bool soupbin_iequals(const std::string& a, const std::string& b);
