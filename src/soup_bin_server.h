#pragma once
#include "soup_bin_connection.h"
#include <algorithm>
#include <future>
#include <memory>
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
     */
    virtual bool IsValid(const std::string& username, const std::string& password) = 0;
};

class AnonymousLoginVerifier : public SoupBinLoginVerifier
{
    public:
    virtual bool IsValid(const std::string&, const std::string&) override { return true; }
};

/***
 * A SoupBin server that listens on a socket
 *
 * Threading: one io thread runs all network work. The server's own state (connections,
 * stored messages, sequence numbers) is only touched on the server strand, and each
 * connection has its own strand. Public methods may be called from any thread.
*/
template<typename CONNECTION>
class SoupBinServer
{
    public:
    /***
     * @param listenPort the port to listen on, or 0 to let the OS pick one (see port())
     * @param sessionId the session clients log in to, at most 10 characters
     */
    explicit SoupBinServer(int32_t listenPort, const std::string& sessionId = "ABC")
            : acceptor(io_context, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), listenPort)),
              sessionId(soupbin_trim(sessionId))
    {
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
     * @returns the port the server is listening on (useful when constructed with port 0)
     */
    uint16_t port() const { return localPort; }

    /***
     * @returns the session clients log in to
     */
    const std::string& session_id() const { return sessionId; }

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

    void send_sequenced(const std::vector<unsigned char>& bytes)
    {
        boost::asio::post(serverStrand, [this, bytes]() {
            uint64_t seq = nextSeq++;
            messages[seq] = bytes;
            for (auto& c : connections)
                if (subscribed.count(c.get()) != 0)
                    c->send_sequenced(seq, bytes);
        });
    }

    /***
     * Send an end of session packet to every logged in client, which closes their connections.
     * New logins are still accepted.
     */
    void end_session()
    {
        boost::asio::post(serverStrand, [this]() {
            for (auto& c : connections)
                if (subscribed.count(c.get()) != 0)
                    c->end_session();
            subscribed.clear();
        });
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
        if (!details.requestedSession.empty() && details.requestedSession != sessionId)
        {
            conn->reject_login('S');
            return;
        }
        // 0 means "start with the next message". A number past the end also starts there.
        uint64_t start = details.requestedSequenceNumber;
        if (start == 0 || start > nextSeq)
            start = nextSeq;
        conn->accept_login(sessionId, start);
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
    const std::string sessionId;
    Owner owner{this};
    // only touched on the server strand
    SoupBinLoginVerifier* loginVerifier = nullptr;
    uint64_t nextSeq = 1;
    std::unordered_map<uint64_t, std::vector<unsigned char>> messages;
    std::vector<std::shared_ptr<CONNECTION>> connections;
    std::unordered_set<SoupBinConnection*> subscribed;
    // declared last so the thread starts after everything above exists
    std::thread runThread;
};
