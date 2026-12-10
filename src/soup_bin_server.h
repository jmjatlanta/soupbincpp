#pragma once
#include "soup_bin_connection.h"
#include <algorithm>
#include <cctype>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <boost/asio.hpp>

class SoupBinLoginVerifier
{
    public:
    virtual ~SoupBinLoginVerifier() = default;
    /***
     * Called on the server's io thread. Throwing counts as a failed login: the client is rejected.
     * The spec makes usernames and passwords case-insensitive: compare them with soupbin_iequals(),
     * or use CredentialVerifier, which does.
     * @param username as the client sent it, without padding
     * @param password as the client sent it, without padding
     */
    virtual bool IsValid(const std::string& username, const std::string& password) = 0;
};

class AnonymousLoginVerifier : public SoupBinLoginVerifier
{
    public:
    virtual bool IsValid(const std::string&, const std::string&) override { return true; }
};

/***
 * Checks logins against a list of usernames and passwords, ignoring case in both (spec 2.3.1).
 * Add every user before clients connect: IsValid runs on the server's io thread.
 */
class CredentialVerifier : public SoupBinLoginVerifier
{
    public:
    /***
     * @param username at most 6 characters, the size of the field
     * @param password at most 10 characters
     * @throws std::invalid_argument if either is too long to ever be sent
     */
    void add_user(const std::string& username, const std::string& password)
    {
        if (username.size() > soupbintcp::login_request::USERNAME.length ||
                password.size() > soupbintcp::login_request::PASSWORD.length)
            throw std::invalid_argument("usernames are at most 6 characters and passwords at most 10");
        users[upper(username)] = password;
    }
    bool IsValid(const std::string& username, const std::string& password) override
    {
        auto itr = users.find(upper(username));
        return itr != users.end() && soupbin_iequals(itr->second, password);
    }

    private:
    static std::string upper(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return (char)std::toupper(c); });
        return text;
    }
    std::unordered_map<std::string, std::string> users; // keyed by the username in upper case
};

/***
 * A SoupBin server that listens on a socket
 *
 * Threading: one io thread runs all network work. The server's own state (connections,
 * stored messages, sequence numbers) is only touched on the server strand, and each
 * connection has its own strand. Public methods may be called from any thread.
 *
 * Sessions: the server serves one session at a time. end_session() ends it for good: its
 * messages are dropped and nobody can log in to it again. start_session() begins the next
 * one, numbered from 1. Between the two, every login is rejected as "session not available".
*/
template<typename CONNECTION>
class SoupBinServer
{
    public:
    /***
     * @param listenPort the port to listen on, or 0 to let the OS pick one (see port())
     * @param sessionId the first session, 1 to 10 letters and digits
     * @throws std::invalid_argument if the session id is not valid
     */
    explicit SoupBinServer(int32_t listenPort, const std::string& sessionId = "ABC")
            : acceptor(io_context, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), listenPort))
    {
        // nothing else runs yet, so the session state can be set directly
        currentSession = activeSession = valid_session_id(sessionId);
        usedSessions.insert(currentSession);
        boost::asio::post(serverStrand, [this]() { do_accept(); });
        runThread = std::thread([this]() { io_context.run(); });
    }

    virtual ~SoupBinServer() { stop(); }

    SoupBinServer(const SoupBinServer&) = delete;
    SoupBinServer& operator=(const SoupBinServer&) = delete;

    /***
     * Stop the io thread, then every connection. Safe to call more than once.
     * A derived class whose members are used by its connections should call this
     * at the start of its own destructor.
     */
    void stop()
    {
        work.reset();
        io_context.stop();
        if (runThread.joinable())
            runThread.join();
        // the io thread is gone, so the connections can be touched from here
        for (auto& c : connections)
            c->stop();
    }

    /***
     * @param verifier checks each login. Without one every login is accepted.
     * Set it before clients connect; the server does not take ownership.
     */
    void set_login_verifier(SoupBinLoginVerifier* verifier)
    {
        boost::asio::post(serverStrand, [this, verifier]() { loginVerifier = verifier; });
    }

    /***
     * @param text sent in a debug packet to each new connection as soon as it is accepted, before
     * anything else; "" (the default) sends none. The spec's example is the server's host name, so
     * someone connecting by hand can check they reached the right server (spec 5.2.2).
     */
    void set_debug_greeting(const std::string& text)
    {
        soupbintcp::debug_packet check(text); // throws now if the text does not fit a packet
        boost::asio::post(serverStrand, [this, text]() { debugGreeting = text; });
    }

    /***
     * Send a debug packet to every open connection, logged in or not (spec 2.1)
     * @throws std::length_error if the text does not fit a packet
     */
    void send_debug(const std::string& text)
    {
        soupbintcp::debug_packet check(text);
        boost::asio::post(serverStrand, [this, text]() {
            for (auto& c : connections)
                c->send_debug(text);
        });
    }

    /***
     * @returns the port the server is listening on (useful when constructed with port 0)
     */
    uint16_t port() const { return localPort; }

    /***
     * @returns the session clients log in to, or "" between end_session() and start_session()
     */
    std::string session_id() const
    {
        std::scoped_lock lock(sessionMutex);
        return currentSession;
    }

    /***
     * @returns the number of open connections, logged in or not.
     * Never call this from the io thread (e.g. from a connection callback): it would deadlock.
     */
    size_t connection_count()
    {
        return with_connections([](const auto& conns) { return conns.size(); });
    }

    void send_unsequenced(const std::vector<unsigned char>& bytes)
    {
        boost::asio::post(serverStrand, [this, bytes]() {
            for (auto& c : connections)
                if (subscribed.count(c.get()) != 0)
                    c->send_unsequenced(bytes);
        });
    }

    /***
     * Add a message to the current session, kept for replay, and send it to every logged in client
     * @returns false, and sends nothing, if there is no session (after end_session())
     */
    bool send_sequenced(const std::vector<unsigned char>& bytes)
    {
        std::scoped_lock lock(sessionMutex);
        if (currentSession.empty())
            return false;
        // posted under the lock, so it lands in the session that was current when it was called
        boost::asio::post(serverStrand, [this, bytes]() {
            if (activeSession.empty())
                return;
            uint64_t seq = nextSeq++;
            messages[seq] = bytes;
            for (auto& c : connections)
                if (subscribed.count(c.get()) != 0)
                    c->send_sequenced(seq, bytes);
        });
        return true;
    }

    /***
     * End the current session (spec 1.4, 2.2.6): send End of Session to every logged in client,
     * which closes their connections, and drop the session's messages. Nobody can log in to it
     * again; until start_session() every login is rejected with 'S'.
     * @returns false if there was no session to end
     */
    bool end_session()
    {
        std::scoped_lock lock(sessionMutex);
        if (currentSession.empty())
            return false;
        currentSession.clear();
        post_end_session();
        return true;
    }

    /***
     * Begin the next session, numbered from 1. A current session is ended first, as by end_session().
     * @param sessionId 1 to 10 letters and digits, never used before by this server: a reused id
     * would let clients of the old session reconnect to it
     * @throws std::invalid_argument if the id is not valid or has been used before
     */
    void start_session(const std::string& sessionId)
    {
        std::string next = valid_session_id(sessionId);
        std::scoped_lock lock(sessionMutex);
        if (usedSessions.count(next) != 0)
            throw std::invalid_argument("session " + next + " has already been used");
        if (!currentSession.empty())
            post_end_session();
        usedSessions.insert(next);
        currentSession = next;
        boost::asio::post(serverStrand, [this, next]() {
            activeSession = next;
            nextSeq = 1;
        });
    }

    /***
     * @returns the session id without padding
     * @throws std::invalid_argument unless it is 1 to 10 letters and digits (spec 2.2.1: alphanumeric)
     */
    static std::string valid_session_id(const std::string& sessionId)
    {
        std::string id = soupbin_trim(sessionId);
        bool alphanumeric = std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) != 0; });
        if (id.empty() || id.size() > soupbintcp::login_accepted::SESSION.length || !alphanumeric)
            throw std::invalid_argument("a session id is 1 to 10 letters and digits, not \"" + sessionId + "\"");
        return id;
    }

    protected:
    /***
     * Run a function on the server strand and wait for its result.
     * Never call this from the io thread (e.g. from a connection callback): it would deadlock.
     * @param func called with the list of connections
     */
    template<typename FUNC>
    auto with_connections(FUNC func) -> std::invoke_result_t<FUNC, const std::vector<std::shared_ptr<CONNECTION>>&>
    {
        using result_t = std::invoke_result_t<FUNC, const std::vector<std::shared_ptr<CONNECTION>>&>;
        std::packaged_task<result_t()> task([this, &func]() { return func(std::as_const(connections)); });
        auto result = task.get_future();
        boost::asio::post(serverStrand, [&task]() { task(); });
        return result.get();
    }

    private:
    /***
     * Post the work of ending the session. Called with sessionMutex held.
     */
    void post_end_session()
    {
        boost::asio::post(serverStrand, [this]() {
            for (auto& c : connections)
                if (subscribed.count(c.get()) != 0)
                    c->end_session();
            subscribed.clear();
            activeSession.clear();
            // the session is over, so nothing can ask for these again
            messages.clear();
        });
    }

    // the rest runs on the server strand

    void do_accept()
    {
        acceptor.async_accept(boost::asio::bind_executor(
                serverStrand, [this](boost::system::error_code ec, boost::asio::ip::tcp::socket socket) {
            if (ec == boost::asio::error::operation_aborted)
                return;
            if (!ec)
            {
                // the connection class is user code: if it throws, drop this socket and keep accepting
                try
                {
                    auto conn = std::make_shared<CONNECTION>(std::move(socket), &owner);
                    conn->start();
                    // queued on the connection's strand after start(), so it is the first thing sent
                    if (!debugGreeting.empty())
                        conn->send_debug(debugGreeting);
                    connections.push_back(std::move(conn));
                }
                catch (...)
                {}
            }
            do_accept();
        }));
    }

    /***
     * @returns the connection, or nullptr if it has already been removed
     */
    std::shared_ptr<CONNECTION> find(SoupBinConnection* conn)
    {
        auto itr =
                std::find_if(connections.begin(), connections.end(), [conn](const auto& c) { return c.get() == conn; });
        return itr == connections.end() ? nullptr : *itr;
    }

    void handle_login(SoupBinConnection* raw, const LoginDetails& details)
    {
        auto conn = find(raw);
        if (conn == nullptr || subscribed.count(raw) != 0)
            return; // gone, or already logged in
        if (loginVerifier != nullptr && !verify(details))
        {
            conn->reject_login('A');
            return;
        }
        // between sessions there is nothing to log in to, and an ended session is gone for good
        if (activeSession.empty() || (!details.requestedSession.empty() && details.requestedSession != activeSession))
        {
            conn->reject_login('S');
            return;
        }
        // 0 means "start with the next message". A number past the end also starts there.
        uint64_t start = details.requestedSequenceNumber;
        if (start == 0 || start > nextSeq)
            start = nextSeq;
        conn->accept_login(activeSession, start);
        // replay and subscribe in one step on the server strand, so a message sent
        // concurrently goes out after the replay and is never missed or repeated
        for (uint64_t seq = start; seq < nextSeq; ++seq)
        {
            auto itr = messages.find(seq);
            if (itr != messages.end())
                conn->send_sequenced(itr->first, itr->second);
        }
        subscribed.insert(raw);
    }

    /***
     * @returns the verifier's answer; an exception counts as a refusal
     */
    bool verify(const LoginDetails& details)
    {
        try
        {
            return loginVerifier->IsValid(details.username, details.password);
        }
        catch (...)
        {
            return false;
        }
    }

    void handle_closed(SoupBinConnection* raw)
    {
        subscribed.erase(raw);
        auto itr =
                std::find_if(connections.begin(), connections.end(), [raw](const auto& c) { return c.get() == raw; });
        if (itr == connections.end())
            return;
        // the connection cancelled its own heartbeat timer as it closed.
        // pending handlers hold their own references, the last one to finish frees the connection
        connections.erase(itr);
    }

    /***
     * Connections call back through this member rather than through the server itself,
     * so the callback never races with the server's own destructor
     */
    struct Owner : public SoupBinConnectionOwner
    {
        explicit Owner(SoupBinServer* server) : server(server) {}
        void on_login(SoupBinConnection* conn, const LoginDetails& details) override
        {
            boost::asio::post(server->serverStrand, [s = server, conn, details]() { s->handle_login(conn, details); });
        }
        void on_closed(SoupBinConnection* conn) override
        {
            boost::asio::post(server->serverStrand, [s = server, conn]() { s->handle_closed(conn); });
        }
        SoupBinServer* server;
    };

    protected:
    // declared first so it is destroyed last, after every socket that uses it
    boost::asio::io_context io_context;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work =
            boost::asio::make_work_guard(io_context);
    boost::asio::strand<boost::asio::io_context::executor_type> serverStrand = boost::asio::make_strand(io_context);
    boost::asio::ip::tcp::acceptor acceptor;
    const uint16_t localPort = acceptor.local_endpoint().port();
    Owner owner{this};
    // Session state as callers see it, changed when a public method is called. Work is posted to the
    // strand with this mutex held, so the strand sees session changes in the order they were made.
    mutable std::mutex sessionMutex;
    std::string currentSession; // "" between sessions
    std::unordered_set<std::string> usedSessions;
    // only touched on the server strand
    SoupBinLoginVerifier* loginVerifier = nullptr;
    std::string debugGreeting;
    std::string activeSession; // the session as the strand sees it, "" between sessions
    uint64_t nextSeq = 1;
    std::unordered_map<uint64_t, std::vector<unsigned char>> messages;
    std::vector<std::shared_ptr<CONNECTION>> connections;
    std::unordered_set<SoupBinConnection*> subscribed;
    // declared last so the thread starts after everything above exists
    std::thread runThread;
};
