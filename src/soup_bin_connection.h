#pragma once
#include "soup_bin_timer.h"
#include "soupbintcp.h"
#include <vector>
#include <unordered_map>
#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <boost/asio.hpp>

class SoupBinConnection;

/***
 * The fields of a login request, with padding removed
 */
struct LoginDetails
{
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
 * Lifetime: nothing runs until start() is called, and stop() must be called before a derived
 * class is destroyed, because both start threads that call virtual functions. SoupBinServer
 * does this for the connections it accepts, and SoupBinClient does it for a client connection.
 * A server side connection is owned by a shared_ptr, and its pending handlers keep it alive,
 * so the server can drop it as soon as it closes.
*/
class SoupBinConnection : public TimerListener, public std::enable_shared_from_this<SoupBinConnection>
{
    public:
    enum class Status
    {
        CONNECTING,
        CONNECTED,
        DISCONNECTED
    };

    /***
     * Create connection to a server from a client
     * @param url the URL to connect to
     * @param username the account to connect as
     * @param password the credentials
     * @param sessionId the session ID to use
     * @param nextSequenceNo The next sequence number (for servers that support replay of sequenced messages)
     */
    SoupBinConnection(const std::string& url, const std::string& username, const std::string& password,
            const std::string& sessionId = "", uint64_t nextSequenceNo = 0);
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
     * @brief begin connecting (client) or reading (server), and start the heartbeat timer.
     * Call once, after the object is fully constructed.
     */
    void start();

    /****
     * @brief stop the heartbeat timer and the io thread (client), then close the socket.
     * Call before the most derived object is destroyed. Safe to call more than once.
     * For a server side connection, the server's io thread must already be stopped.
     */
    void stop();

    /****
     * @brief stop sending heartbeats. Blocks until the timer thread has finished.
     * Never call from OnTimer.
     */
    void stop_heartbeat();

    /***
     * Stores message for repeats, plus sends it
     * @param seqNo the sequence number
     * @param bytes the data
    */
    virtual void send_sequenced(uint64_t seqNo, const std::vector<unsigned char>& bytes);

    /****
     * send a message, use the next sequence number
     * @param bytes the message
    */
    virtual void send_sequenced(const std::vector<unsigned char>& bytes);

    /*****
     * @brief send an unsequenced message
     * @param bytes the message
    */
    void send_unsequenced(const std::vector<unsigned char>& bytes);

    /****
     * @brief (server side) tell the client its login worked
     * @param session the session id
     * @param nextSequenceNumber the sequence number of the next sequenced message the client will receive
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
     */
    void logout();

    /***
     * @param increment TRUE if the number should be incremented due to this call
     * @returns the next sequence number
    */
    uint64_t get_next_seq(bool increment = true);

    /*****
     * @returns the session id for this object
    */
    std::string get_session_id() const;

    /****
     * @brief Called on the timer thread when the heartbeat timer expires
     * @param msSince timer milliseconds since the start of the timer
    */
    virtual void OnTimer(uint64_t msSince) override;

    /****
     * @brief close the connection. Safe to call from any thread.
     */
    void close();

    bool is_connected() const { return status == Status::CONNECTED; }

    public:
    std::atomic<Status> status = Status::CONNECTING;

    protected:
    // these are called on the strand when messages come in.
    // After a login rejected, logout request or end of session the connection closes itself.
    virtual void on_debug(const soupbintcp::debug_packet&) {}
    virtual void on_login_accepted(const soupbintcp::login_accepted&) { status = Status::CONNECTED; }
    virtual void on_login_rejected(const soupbintcp::login_rejected&) {}
    virtual void on_sequenced_data(const soupbintcp::sequenced_data&) {}
    virtual void on_unsequenced_data(const soupbintcp::unsequenced_data&) {}
    // by default passes the request to the owner (the server) to accept or reject
    virtual void on_login_request(const soupbintcp::login_request& in);
    virtual void on_logout_request(const soupbintcp::logout_request&) {}
    virtual void on_server_heartbeat(const soupbintcp::server_heartbeat&) {}
    virtual void on_client_heartbeat(const soupbintcp::client_heartbeat&) {}
    virtual void on_end_of_session(const soupbintcp::end_of_session&) {}
    void set_session_id(const std::string& id);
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

    protected:
    const std::string username;
    const std::string password;
    const bool localIsServer = false;
    std::atomic<uint64_t> nextSeq = 0;
    std::unordered_map<uint64_t, std::vector<unsigned char>> messages; // only touched on the strand
    boost::asio::io_context io_context;                                // only used by clients, servers share theirs
    boost::asio::ip::tcp::socket skt;
    boost::asio::strand<boost::asio::any_io_executor> strand;
    std::thread readerThread;
    std::deque<std::vector<unsigned char>> write_msgs; // only touched on the strand
    bool closeAfterWrite = false;                      // only touched on the strand
    soupbintcp::incoming_message currentIncoming;      // only touched on the strand
    SoupBinConnectionOwner* parent = nullptr;

    private:
    std::string host; // client only
    std::string port; // client only
    std::atomic<bool> closeReported = false;
    mutable std::mutex sessionIdMutex;
    std::string sessionId;
    // declared last so it is destroyed before everything it uses
    std::optional<Timer> heartbeatTimer; // fires off a heartbeat packet every second, created by start()
};

/***
 * @returns the text with leading and trailing spaces and NULs removed
 */
std::string soupbin_trim(const std::string& in);
