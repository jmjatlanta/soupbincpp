#include <gtest/gtest.h>
#include "soup_bin_server.h"
#include "soup_bin_client.h"
#include <thread>
#include <array>

/***
 * Poll until the condition is true or the timeout passes
 * @returns the final value of the condition
 */
template<typename PRED>
static bool wait_for(PRED pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
{
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred())
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}
#include <functional>
#include <future>

class MyConnection : public SoupBinConnection
{
    public:
    MyConnection(boost::asio::ip::tcp::socket socket, MessageRepeater* parent)
            : SoupBinConnection(std::move(socket), parent)
    {}
    MyConnection(const std::string& url, const std::string& username, const std::string& password,
            const std::string& sessionId, uint64_t seqNum)
            : SoupBinConnection(url, username, password, sessionId, seqNum)
    {}
    // the on_* callbacks run on the io thread, the getters on the test thread
    virtual void on_client_heartbeat(const soupbintcp::client_heartbeat&) override { numClientHeartbeats++; }
    virtual void on_server_heartbeat(const soupbintcp::server_heartbeat&) override { numServerHeartbeats++; }
    virtual void on_login_accepted(const soupbintcp::login_accepted& in) override
    {
        nextSeq = in.get_int(soupbintcp::login_accepted::SEQUENCE_NUMBER);
        set_session_id(in.get_string(soupbintcp::login_accepted::SESSION));
    }
    void on_login_rejected(const soupbintcp::login_rejected& in) override
    {
        rejectReason = (char)in.get_raw_byte(soupbintcp::login_rejected::REJECT_REASON_CODE.offset);
    }
    void on_end_of_session(const soupbintcp::end_of_session&) override { endOfSession = true; }
    void on_sequenced_data(const soupbintcp::sequenced_data& in) override
    {
        uint64_t seq = get_next_seq();
        std::scoped_lock lock(receivedMutex);
        received.emplace(seq, in.get_message());
    }
    std::unordered_map<uint64_t, std::vector<unsigned char>> GetReceived()
    {
        std::scoped_lock lock(receivedMutex);
        return received;
    }
    std::atomic<uint32_t> numClientHeartbeats = 0;
    std::atomic<uint32_t> numServerHeartbeats = 0;
    std::atomic<char> rejectReason = 0;
    std::atomic<bool> endOfSession = false;

    private:
    std::mutex receivedMutex;
    std::unordered_map<uint64_t, std::vector<unsigned char>> received;
};

class MySoupBinServer : public SoupBinServer<MyConnection>
{
    public:
    // port 0 lets the OS pick a free port, see port()
    MySoupBinServer(uint32_t port = 0, const std::string& session = "ABC") : SoupBinServer(port, session) {}
    uint32_t GetNumClientHeartbeats()
    {
        return with_connections([](const auto& conns) {
            uint32_t total = 0;
            for (auto& c : conns)
                total += c->numClientHeartbeats;
            return total;
        });
    }
    uint32_t GetNumServerHeartbeats()
    {
        return with_connections([](const auto& conns) {
            uint32_t total = 0;
            for (auto& c : conns)
                total += c->numServerHeartbeats;
            return total;
        });
    }
    std::string Address() { return "127.0.0.1:" + std::to_string(port()); }
};
class MySoupBinClient
{
    public:
    MySoupBinClient(const std::string& url, const std::string& user, const std::string& pw,
            const std::string& sessionId = "", uint64_t nextSeqNum = 0)
            : client(url, user, pw, sessionId, nextSeqNum)
    {}
    uint32_t GetNumClientHeartbeats() { return client.connection().numClientHeartbeats; }
    uint32_t GetNumServerHeartbeats() { return client.connection().numServerHeartbeats; }
    uint64_t GetCurrentSequenceNo() { return client.connection().get_next_seq(false); }
    std::string GetSessionId() { return client.connection().get_session_id(); }
    std::string GetMessage(uint64_t msgNo)
    {
        auto msgs = client.connection().GetReceived();
        std::vector<unsigned char> vec = msgs[msgNo];
        return std::string(vec.begin(), vec.end());
    }
    std::unordered_map<uint64_t, std::vector<unsigned char>> GetMessages() { return client.connection().GetReceived(); }
    SoupBinClient<MyConnection> client;
};

TEST(SoupBinServerTests, ServerStartStop)
{
    MySoupBinServer server;
    std::this_thread::sleep_for(std::chrono::seconds(2));
}

TEST(SoupBinServerTests, OneClient)
{
    MySoupBinServer server;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    MySoupBinClient client(server.Address(), "test1", "password");
    // wait 1.5 seconds
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    // we should have sent 1 heartbeat request and received 1 heartbeat response
    EXPECT_EQ(server.GetNumClientHeartbeats(), 1);
    EXPECT_EQ(server.GetNumServerHeartbeats(), 0);
    EXPECT_EQ(client.GetNumClientHeartbeats(), 0);
    EXPECT_EQ(client.GetNumServerHeartbeats(), 1);
    // see HeartbeatsOnlyWhenIdle for what happens when data is flowing
}

TEST(SoupBinServerTests, ServerReconnect)
{
    MySoupBinServer server;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    std::shared_ptr<MySoupBinClient> client = std::make_shared<MySoupBinClient>(server.Address(), "test1", "password");
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // send sequenced packets to the client
    for (int i = 0; i < 3; ++i)
    {
        std::string msg = "Hello" + std::to_string(i);
        server.send_sequenced(std::vector<unsigned char>(msg.begin(), msg.end()));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    // client should have 3 messages
    auto msgs = client->GetMessages();
    EXPECT_EQ(msgs.size(), 3);
    EXPECT_EQ(client->GetMessage(1), "Hello0");
    EXPECT_EQ(client->GetMessage(3), "Hello2");
    // next sequence number should be 4
    uint64_t nextSequenceNo = client->GetCurrentSequenceNo();
    EXPECT_EQ(nextSequenceNo, 4);
    // disconnect abruptly and ask for messages from 2
    std::string sessionId = client->GetSessionId();
    client = std::make_shared<MySoupBinClient>(server.Address(), "test1", "password", sessionId, 2);
    // client should only have messages 2 and 3
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_EQ(client->GetCurrentSequenceNo(), 4);
    msgs = client->GetMessages();
    EXPECT_EQ(msgs.size(), 2);
    EXPECT_EQ(client->GetMessage(2), "Hello1");
    EXPECT_EQ(client->GetMessage(3), "Hello2");
}

TEST(SoupBinServerTests, ReplayAndLiveMessagesStayInOrder)
{
    MySoupBinServer server;
    auto send = [&server](int i) {
        std::string msg = "Msg" + std::to_string(i);
        server.send_sequenced(std::vector<unsigned char>(msg.begin(), msg.end()));
    };
    // messages sent before the client exists must be replayed
    for (int i = 1; i <= 50; ++i)
        send(i);
    // log in asking for everything while the server keeps sending
    MySoupBinClient client(server.Address(), "test1", "password", "", 1);
    for (int i = 51; i <= 100; ++i)
        send(i);
    for (int tries = 0; tries < 100 && client.GetMessages().size() < 100; ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    // every message exactly once, in sequence order
    ASSERT_EQ(client.GetMessages().size(), 100u);
    for (int i = 1; i <= 100; ++i)
        EXPECT_EQ(client.GetMessage(i), "Msg" + std::to_string(i));
}

TEST(SoupBinServerTests, ServerShutsDownWithClientConnected)
{
    auto server = std::make_unique<MySoupBinServer>();
    MySoupBinClient client(server->Address(), "test1", "password");
    ASSERT_TRUE(wait_for([&]() { return !client.GetSessionId().empty(); }));
    // Destroy the server on another thread so a hang fails the test instead of blocking it.
    // The thread owns the server and the promise, so if it hangs and is detached,
    // nothing it uses goes out of scope when this test returns.
    std::promise<void> done;
    auto finished = done.get_future();
    std::thread destroyer([server = std::move(server), done = std::move(done)]() mutable {
        server.reset();
        done.set_value();
    });
    if (finished.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
    {
        destroyer.detach();
        FAIL() << "server destructor hung with a client connected";
    }
    destroyer.join();
}

/***
 * Connect a raw socket to the server, send bytes, and report whether the
 * server closed the connection within the timeout
 */
static bool server_disconnects_after(uint16_t port, const std::vector<unsigned char>& bytes)
{
    boost::asio::io_context ctx;
    boost::asio::ip::tcp::socket skt(ctx);
    skt.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), port));
    boost::asio::write(skt, boost::asio::buffer(bytes));

    bool closed = false;
    std::array<unsigned char, 256> buf;
    std::function<void()> read_more = [&]() {
        skt.async_read_some(boost::asio::buffer(buf), [&](boost::system::error_code ec, std::size_t) {
            if (ec)
                closed = true; // eof or reset: the server hung up
            else
                read_more(); // ignore heartbeats and keep waiting
        });
    };
    read_more();
    ctx.run_for(std::chrono::seconds(3));
    return closed;
}

TEST(SoupBinServerTests, ZeroLengthHeaderDisconnects)
{
    MySoupBinServer server;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    // a length of 0 used to underflow to a huge read size
    EXPECT_TRUE(server_disconnects_after(server.port(), {0, 0, 'H'}));
}

TEST(SoupBinServerTests, UnknownPacketTypeDisconnects)
{
    MySoupBinServer server;
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_TRUE(server_disconnects_after(server.port(), {0, 1, 'Q'}));
}

class PasswordVerifier : public SoupBinLoginVerifier
{
    public:
    bool IsValid(const std::string& username, const std::string& password) override
    {
        return username == "test1" && password == "secret";
    }
};

static void send_text(MySoupBinServer& server, const std::string& msg)
{
    server.send_sequenced(std::vector<unsigned char>(msg.begin(), msg.end()));
}

TEST(SoupBinServerTests, LoginVerifierAcceptsGoodPassword)
{
    PasswordVerifier verifier;
    MySoupBinServer server;
    server.set_login_verifier(&verifier);
    MySoupBinClient client(server.Address(), "test1", "secret");
    EXPECT_TRUE(wait_for([&]() { return client.GetSessionId() == "       ABC"; }));
    send_text(server, "Hello");
    EXPECT_TRUE(wait_for([&]() { return client.GetMessages().size() == 1; }));
    EXPECT_EQ(client.client.connection().rejectReason, 0);
}

TEST(SoupBinServerTests, LoginVerifierRejectsBadPassword)
{
    PasswordVerifier verifier;
    MySoupBinServer server;
    server.set_login_verifier(&verifier);
    MySoupBinClient client(server.Address(), "test1", "wrong");
    EXPECT_TRUE(wait_for([&]() { return client.client.connection().rejectReason == 'A'; }));
    // both sides close, and the server forgets the connection
    EXPECT_TRUE(wait_for([&]() { return !client.client.connection().is_connected(); }));
    EXPECT_TRUE(wait_for([&]() { return server.connection_count() == 0; }));
    // and it is never sent data
    send_text(server, "Hello");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT_EQ(client.GetMessages().size(), 0u);
}

TEST(SoupBinServerTests, UnknownSessionRejected)
{
    MySoupBinServer server(0, "ABC");
    MySoupBinClient client(server.Address(), "test1", "password", "OTHER", 0);
    EXPECT_TRUE(wait_for([&]() { return client.client.connection().rejectReason == 'S'; }));
    EXPECT_TRUE(wait_for([&]() { return server.connection_count() == 0; }));
}

TEST(SoupBinServerTests, MatchingSessionAccepted)
{
    MySoupBinServer server(0, "ABC");
    MySoupBinClient client(server.Address(), "test1", "password", "ABC", 0);
    EXPECT_TRUE(wait_for([&]() { return client.GetSessionId() == "       ABC"; }));
    EXPECT_EQ(client.client.connection().rejectReason, 0);
}

TEST(SoupBinServerTests, SequenceZeroStartsWithNextMessage)
{
    MySoupBinServer server;
    send_text(server, "Old1");
    send_text(server, "Old2");
    send_text(server, "Old3");
    // 0 means: no replay, start with the next message generated
    MySoupBinClient client(server.Address(), "test1", "password", "", 0);
    EXPECT_TRUE(wait_for([&]() { return !client.GetSessionId().empty(); }));
    EXPECT_EQ(client.GetCurrentSequenceNo(), 4u);
    send_text(server, "New4");
    EXPECT_TRUE(wait_for([&]() { return client.GetMessages().size() == 1; }));
    EXPECT_EQ(client.GetMessage(4), "New4");
}

TEST(SoupBinServerTests, SequencePastTheEndStartsWithNextMessage)
{
    MySoupBinServer server;
    send_text(server, "Old1");
    MySoupBinClient client(server.Address(), "test1", "password", "", 50);
    EXPECT_TRUE(wait_for([&]() { return !client.GetSessionId().empty(); }));
    EXPECT_EQ(client.GetCurrentSequenceNo(), 2u);
}

TEST(SoupBinServerTests, LogoutClosesConnection)
{
    MySoupBinServer server;
    MySoupBinClient client(server.Address(), "test1", "password");
    EXPECT_TRUE(wait_for([&]() { return !client.GetSessionId().empty(); }));
    EXPECT_EQ(server.connection_count(), 1u);
    client.client.connection().logout();
    EXPECT_TRUE(wait_for([&]() { return server.connection_count() == 0; }));
    EXPECT_TRUE(wait_for([&]() { return !client.client.connection().is_connected(); }));
}

TEST(SoupBinServerTests, DisconnectedClientsAreRemoved)
{
    MySoupBinServer server;
    {
        MySoupBinClient client1(server.Address(), "test1", "password");
        MySoupBinClient client2(server.Address(), "test2", "password");
        EXPECT_TRUE(wait_for([&]() { return server.connection_count() == 2; }));
    }
    EXPECT_TRUE(wait_for([&]() { return server.connection_count() == 0; }));
    // sending to nobody is fine
    send_text(server, "Hello");
    EXPECT_EQ(server.connection_count(), 0u);
}

TEST(SoupBinServerTests, EndOfSessionClosesClients)
{
    MySoupBinServer server;
    MySoupBinClient client(server.Address(), "test1", "password");
    EXPECT_TRUE(wait_for([&]() { return !client.GetSessionId().empty(); }));
    server.end_session();
    EXPECT_TRUE(wait_for([&]() { return client.client.connection().endOfSession.load(); }));
    EXPECT_TRUE(wait_for([&]() { return !client.client.connection().is_connected(); }));
    EXPECT_TRUE(wait_for([&]() { return server.connection_count() == 0; }));
}

TEST(SoupBinServerTests, HeartbeatsOnlyWhenIdle)
{
    MySoupBinServer server;
    MySoupBinClient client(server.Address(), "test1", "password");
    ASSERT_TRUE(wait_for([&]() { return !client.GetSessionId().empty(); }));
    uint32_t serverHeartbeatsBefore = client.GetNumServerHeartbeats();
    uint32_t clientHeartbeatsBefore = server.GetNumClientHeartbeats();
    // the server sends data more often than once a second, the client sends nothing
    for (int i = 0; i < 12; ++i)
    {
        send_text(server, "Tick" + std::to_string(i));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    // so the server has no reason to send a heartbeat, while the client must keep sending them
    EXPECT_EQ(client.GetNumServerHeartbeats(), serverHeartbeatsBefore);
    EXPECT_GE(server.GetNumClientHeartbeats(), clientHeartbeatsBefore + 2);
}

/***
 * A connection with short heartbeat timing, so idle tests run quickly
 */
class QuickTimeoutConnection : public MyConnection
{
    public:
    QuickTimeoutConnection(boost::asio::ip::tcp::socket socket, SoupBinConnectionOwner* parent)
            : MyConnection(std::move(socket), parent)
    {
        set_heartbeat_timing(std::chrono::milliseconds(100), std::chrono::milliseconds(500));
    }
    QuickTimeoutConnection(const std::string& url, const std::string& username, const std::string& password)
            : MyConnection(url, username, password, "", 0)
    {
        set_heartbeat_timing(std::chrono::milliseconds(100), std::chrono::milliseconds(500));
    }
};

TEST(SoupBinServerTests, ServerClosesIdleClient)
{
    SoupBinServer<QuickTimeoutConnection> server(0);
    // log in, then never send anything again
    soupbintcp::login_request login;
    login.set_string(soupbintcp::login_request::USERNAME, "test1");
    EXPECT_TRUE(server_disconnects_after(server.port(), login.get_record_as_vec()));
    EXPECT_TRUE(wait_for([&]() { return server.connection_count() == 0; }));
}

TEST(SoupBinServerTests, ClientClosesIdleServer)
{
    // a server that accepts the connection and then never sends anything
    boost::asio::io_context ctx;
    boost::asio::ip::tcp::acceptor acceptor(ctx, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), 0));
    boost::asio::ip::tcp::socket silent(ctx);
    std::thread acceptThread([&]() { acceptor.accept(silent); });

    SoupBinClient<QuickTimeoutConnection> client(
            "127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()), "test1", "password");
    acceptThread.join();
    EXPECT_TRUE(wait_for([&]() { return client.connection().is_connected(); }));
    EXPECT_TRUE(wait_for([&]() { return !client.connection().is_connected(); }, std::chrono::milliseconds(2000)));
}

TEST(SoupBinServerTests, HeartbeatsKeepIdleConnectionsOpen)
{
    SoupBinServer<QuickTimeoutConnection> server(0);
    SoupBinClient<QuickTimeoutConnection> client("127.0.0.1:" + std::to_string(server.port()), "test1", "password");
    EXPECT_TRUE(wait_for([&]() { return server.connection_count() == 1; }));
    // several idle timeouts pass with no data, only heartbeats
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    EXPECT_TRUE(client.connection().is_connected());
    EXPECT_EQ(server.connection_count(), 1u);
}
