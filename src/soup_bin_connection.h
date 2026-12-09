#pragma once
#include "soup_bin_timer.h"
#include "soupbintcp.h"
#include <vector>
#include <unordered_map>
#include <atomic>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <boost/asio.hpp>

class SoupBinConnection;

class MessageRepeater
{
    public:
    virtual ~MessageRepeater() = default;
    /***
     * Called when a client has logged in. Queues any stored messages from startPos onward,
     * then starts sending new sequenced messages to the connection.
     * @param conn the connection that logged in
     * @param startPos the first sequence number to replay, or 0 for no replay
     */
    virtual void repeat_from(SoupBinConnection* conn, uint64_t startPos) = 0;
};

/***
 * Represents a connected client or server
 *
 * Threading: every socket operation and every on_* callback runs on this connection's strand.
 * The public send methods may be called from any thread; they post their work to the strand.
 *
 * Lifetime: nothing runs until start() is called, and stop() must be called before a derived
 * class is destroyed, because both start threads that call virtual functions. SoupBinServer
 * does this for the connections it accepts, and SoupBinClient does it for a client connection.
*/
class SoupBinConnection : public TimerListener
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
     * @param parent the parent that implements the MessageRepeater interface
     */
    SoupBinConnection(boost::asio::ip::tcp::socket skt, MessageRepeater* parent);

    virtual ~SoupBinConnection();
    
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
    SoupBinConnection(const SoupBinConnection&) = delete;
    SoupBinConnection& operator=(const SoupBinConnection&) = delete;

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
    // these are called on the strand when messages come in
    virtual void on_debug(const soupbintcp::debug_packet&) {}
    virtual void on_login_accepted(const soupbintcp::login_accepted&) { status = Status::CONNECTED; }
    virtual void on_login_rejected(const soupbintcp::login_rejected&) {}
    virtual void on_sequenced_data(const soupbintcp::sequenced_data&) {}
    virtual void on_unsequenced_data(const soupbintcp::unsequenced_data&) {}
    virtual void on_login_request(const soupbintcp::login_request& in);
    virtual void on_logout_request(const soupbintcp::logout_request&) {}
    virtual void on_server_heartbeat(const soupbintcp::server_heartbeat&) {} 
    virtual void on_client_heartbeat(const soupbintcp::client_heartbeat&) {}
    virtual void on_end_of_session(const soupbintcp::end_of_session&) {}
    void set_session_id(const std::string& id);
    void send(const std::vector<unsigned char>& bytes);

    // boost asio, all called on the strand
    void do_connect(const boost::asio::ip::tcp::resolver::results_type& endpoints);
    void do_read_header();
    void do_read_body();
    void do_write();
    void queue_write(std::vector<unsigned char> bytes);
    void close_socket();

    protected:
    const std::string username;
    const std::string password;
    const bool localIsServer = false;
    std::atomic<uint64_t> nextSeq = 0;
    std::unordered_map<uint64_t, std::vector<unsigned char> > messages; // only touched on the strand
    boost::asio::io_context io_context; // only used by clients, servers share theirs
    boost::asio::ip::tcp::socket skt;
    boost::asio::strand<boost::asio::any_io_executor> strand;
    std::thread readerThread;
    std::deque<std::vector<unsigned char> > write_msgs; // only touched on the strand
    soupbintcp::incoming_message currentIncoming; // only touched on the strand
    MessageRepeater* parent = nullptr;

    private:
    std::string host; // client only
    std::string port; // client only
    mutable std::mutex sessionIdMutex;
    std::string sessionId;
    // declared last so it is destroyed before everything it uses
    std::optional<Timer> heartbeatTimer; // fires off a heartbeat packet every second, created by start()
};
