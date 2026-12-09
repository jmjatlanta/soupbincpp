#pragma once
#include "soup_bin_connection.h"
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
    SoupBinServer(int32_t listenPort)
            : acceptor(io_context, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), listenPort))
    {
        boost::asio::post(serverStrand, [this]() { do_accept(); });
        runThread = std::thread([this]() { io_context.run(); } );
    }

    virtual ~SoupBinServer()
    {
        stop();
    }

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
        for(auto& c : connections)
            c->stop();
    }

    SoupBinServer(const SoupBinServer&) = delete;
    SoupBinServer& operator=(const SoupBinServer&) = delete;

    void set_login_verifier(SoupBinLoginVerifier* verifier) { loginVerifier = verifier; }

    /***
     * @returns the port the server is listening on (useful when constructed with port 0)
     */
    uint16_t port() const { return localPort; }

    void send_unsequenced(const std::vector<unsigned char>& bytes)
    {
        boost::asio::post(serverStrand, [this, bytes]() {
            for(auto& c : connections)
                if (subscribed.count(c.get()) != 0)
                    c->send_unsequenced(bytes);
        });
    }

    void send_sequenced(const std::vector<unsigned char>& bytes)
    {
        boost::asio::post(serverStrand, [this, bytes]() {
            uint64_t seq = nextSeq++;
            messages[seq] = bytes;
            for(auto& c : connections)
                if (subscribed.count(c.get()) != 0)
                    c->send_sequenced(seq, bytes);
        });
    }

    /***
     * Called from a connection's strand after its login is accepted
     */
    void repeat_from(SoupBinConnection* conn, uint64_t startPos)
    {
        boost::asio::post(serverStrand, [this, conn, startPos]() {
            // replay and subscribe in one step on the server strand, so a message
            // sent concurrently goes out after the replay and is never missed or repeated
            for(uint64_t seq = startPos; seq != 0 && seq < nextSeq; ++seq)
            {
                auto itr = messages.find(seq);
                if (itr != messages.end())
                    conn->send_sequenced(itr->first, itr->second);
            }
            subscribed.insert(conn);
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
    // boost asio, runs on the server strand
    void do_accept()
    {
        acceptor.async_accept(boost::asio::bind_executor(serverStrand,
                [this](boost::system::error_code ec, boost::asio::ip::tcp::socket socket) {
            if (ec == boost::asio::error::operation_aborted)
                return;
            if (!ec)
            {
                auto conn = std::make_shared<CONNECTION>(std::move(socket), &repeater);
                conn->start();
                connections.push_back(std::move(conn));
            }
            do_accept();
        }));
    }

    /***
     * Connections call back through this member rather than through the server itself,
     * so the callback never races with the server's own destructor
     */
    struct Repeater : public MessageRepeater
    {
        explicit Repeater(SoupBinServer* server) : server(server) {}
        void repeat_from(SoupBinConnection* conn, uint64_t startPos) override { server->repeat_from(conn, startPos); }
        SoupBinServer* server;
    };

    protected:
    // declared first so it is destroyed last, after every socket that uses it
    boost::asio::io_context io_context;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type> work = boost::asio::make_work_guard(io_context);
    boost::asio::strand<boost::asio::io_context::executor_type> serverStrand = boost::asio::make_strand(io_context);
    boost::asio::ip::tcp::acceptor acceptor;
    const uint16_t localPort = acceptor.local_endpoint().port();
    SoupBinLoginVerifier* loginVerifier = nullptr;
    Repeater repeater{this};
    // only touched on the server strand
    uint64_t nextSeq = 1;
    std::unordered_map<uint64_t, std::vector<unsigned char> > messages;
    std::vector<std::shared_ptr<CONNECTION> > connections;
    std::unordered_set<SoupBinConnection*> subscribed;
    // declared last so the thread starts after everything above exists
    std::thread runThread;
};
