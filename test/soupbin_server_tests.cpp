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
    void on_login_rejected(const soupbintcp::login_rejected& in) override
    {
        rejectReason = (char)in.get_raw_byte(soupbintcp::login_rejected::REJECT_REASON_CODE.offset);
    }
    void on_end_of_session(const soupbintcp::end_of_session&) override { endOfSession = true; }
    void on_unsequenced_data(const soupbintcp::unsequenced_data&) override { numUnsequenced++; }
    void on_protocol_error(const std::string&) override { numProtocolErrors++; }
    void on_debug(const soupbintcp::debug_packet& in) override
    {
        std::scoped_lock lock(receivedMutex);
        debugTexts.push_back(in.text());
    }
    std::vector<std::string> GetDebugTexts()
    {
        std::scoped_lock lock(receivedMutex);
        return debugTexts;
    }
    void on_sequenced_data(uint64_t seq, const soupbintcp::sequenced_data& in) override
    {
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
    std::atomic<uint32_t> numUnsequenced = 0;
    std::atomic<uint32_t> numProtocolErrors = 0;

    private:
    std::mutex receivedMutex;
    std::unordered_map<uint64_t, std::vector<unsigned char>> received;
    std::vector<std::string> debugTexts;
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
    std::vector<std::string> GetDebugTexts()
    {
        return with_connections([](const auto& conns) {
            std::vector<std::string> texts;
            for (auto& c : conns)
                for (auto& t : c->GetDebugTexts())
                    texts.push_back(t);
            return texts;
        });
    }
    uint32_t GetNumUnsequenced()
    {
        return with_connections([](const auto& conns) {
            uint32_t total = 0;
            for (auto& c : conns)
                total += c->numUnsequenced;
            return total;
        });
    }
    std::string Address() { return "127.0.0.1:" + std::to_string(port()); }
};
class MySoupBinClient
{
    public:
    MySoupBinClient(const std::string& url, const std::string& user, const std::string& pw,
            const std::string& sessionId = "", uint64_t nextSeqNum = 1)
            : client(url, user, pw, sessionId, nextSeqNum)
    {}
    uint32_t GetNumClientHeartbeats() { return client.connection().numClientHeartbeats; }
    uint32_t GetNumServerHeartbeats() { return client.connection().numServerHeartbeats; }
    uint64_t GetCurrentSequenceNo() { return client.connection().next_sequence_number(); }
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

class PasswordVerifier : public CredentialVerifier
{
    public:
    PasswordVerifier() { add_user("test1", "secret"); }
};

template<typename SERVER>
static void send_text_to(SERVER& server, const std::string& msg)
{
    server.send_sequenced(std::vector<unsigned char>(msg.begin(), msg.end()));
}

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
    EXPECT_TRUE(wait_for([&]() { return client.GetSessionId() == "ABC"; }));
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
    EXPECT_TRUE(wait_for([&]() { return client.GetSessionId() == "ABC"; }));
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

TEST(SoupBinServerTests, BaseConnectionTracksSessionAndSequence)
{
    // no overrides at all: the library itself follows the session and the sequence numbers
    SoupBinServer<SoupBinConnection> server(0, "SESS1");
    send_text_to(server, "Old1");
    send_text_to(server, "Old2");
    SoupBinClient<SoupBinConnection> client("127.0.0.1:" + std::to_string(server.port()), "test1", "password", "", 0);
    ASSERT_TRUE(wait_for([&]() { return client.connection().is_logged_in(); }));
    EXPECT_EQ(client.connection().get_session_id(), "SESS1");
    // 0 was requested, so counting starts with the next message the server generates
    EXPECT_EQ(client.connection().next_sequence_number(), 3u);
    send_text_to(server, "New3");
    send_text_to(server, "New4");
    EXPECT_TRUE(wait_for([&]() { return client.connection().next_sequence_number() == 5u; }));
}

TEST(SoupBinServerTests, UnsequencedDataIsNotCounted)
{
    MySoupBinServer server;
    MySoupBinClient client(server.Address(), "test1", "password");
    ASSERT_TRUE(wait_for([&]() { return client.client.connection().is_logged_in(); }));
    std::string text = "Unsequenced";
    server.send_unsequenced(std::vector<unsigned char>(text.begin(), text.end()));
    send_text(server, "Sequenced1");
    EXPECT_TRUE(wait_for([&]() { return client.GetMessages().size() == 1; }));
    EXPECT_EQ(client.GetMessage(1), "Sequenced1");
    EXPECT_EQ(client.GetCurrentSequenceNo(), 2u);
}

TEST(SoupBinServerTests, LoggedInStateFollowsTheLogin)
{
    PasswordVerifier verifier;
    MySoupBinServer server;
    server.set_login_verifier(&verifier);

    MySoupBinClient rejected(server.Address(), "test1", "wrong");
    EXPECT_TRUE(wait_for([&]() { return rejected.client.connection().rejectReason == 'A'; }));
    EXPECT_FALSE(rejected.client.connection().is_logged_in());

    MySoupBinClient accepted(server.Address(), "test1", "secret");
    EXPECT_TRUE(wait_for([&]() { return accepted.client.connection().is_logged_in(); }));
    EXPECT_TRUE(accepted.client.connection().is_connected());
    accepted.client.connection().logout();
    EXPECT_TRUE(wait_for([&]() { return !accepted.client.connection().is_connected(); }));
    EXPECT_FALSE(accepted.client.connection().is_logged_in());
}

TEST(SoupBinServerTests, NoHeartbeatsBeforeLogin)
{
    MySoupBinServer server;
    // connect without logging in, and listen for longer than a heartbeat interval
    boost::asio::io_context ctx;
    boost::asio::ip::tcp::socket skt(ctx);
    skt.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), server.port()));
    std::array<unsigned char, 256> buf;
    size_t received = 0;
    skt.async_read_some(
            boost::asio::buffer(buf), [&](boost::system::error_code ec, std::size_t n) { received = ec ? 0 : n; });
    ctx.run_for(std::chrono::milliseconds(1500));
    // the first thing a server sends must be the answer to a login
    EXPECT_EQ(received, 0u);
}

static std::vector<unsigned char> packet(char type)
{
    return {0, 1, (unsigned char)type};
}

static std::vector<unsigned char> login_accepted_packet()
{
    soupbintcp::login_accepted msg;
    msg.set_string(soupbintcp::login_accepted::SESSION, "       ABC");
    msg.set_int(soupbintcp::login_accepted::SEQUENCE_NUMBER, 1);
    return msg.get_record_as_vec();
}

static std::vector<unsigned char> concat(std::vector<unsigned char> a, const std::vector<unsigned char>& b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

TEST(SoupBinServerTests, ServerRejectsPacketsOnlyAServerSends)
{
    MySoupBinServer server;
    for (char type : {'A', 'J', 'S', 'H', 'Z'})
        EXPECT_TRUE(server_disconnects_after(server.port(), packet(type))) << "packet type " << type;
}

TEST(SoupBinServerTests, ServerRejectsDataBeforeLogin)
{
    MySoupBinServer server;
    EXPECT_TRUE(server_disconnects_after(server.port(), packet('U')));
}

TEST(SoupBinServerTests, ServerRejectsSecondLoginRequest)
{
    MySoupBinServer server;
    soupbintcp::login_request login;
    login.set_string(soupbintcp::login_request::USERNAME, "test1");
    EXPECT_TRUE(server_disconnects_after(server.port(), concat(login.get_record_as_vec(), login.get_record_as_vec())));
}

TEST(SoupBinServerTests, ServerReceivesUnsequencedDataAfterLogin)
{
    MySoupBinServer server;
    MySoupBinClient client(server.Address(), "test1", "password");
    std::vector<unsigned char> data{'h', 'i'};
    ASSERT_TRUE(wait_for([&]() { return client.client.connection().is_logged_in(); }));
    EXPECT_TRUE(client.client.send_unsequenced(data));
    EXPECT_TRUE(wait_for([&]() { return server.GetNumUnsequenced() == 1; }));
}

struct FakeServerResult
{
    bool disconnected = false;
    uint32_t protocolErrors = 0;
    uint64_t nextSequenceNumber = 0;
};

/***
 * Accept one client, read its login request, answer with the given bytes,
 * then report what the client made of them
 */
static FakeServerResult client_receives(const std::vector<unsigned char>& bytes)
{
    boost::asio::io_context ctx;
    boost::asio::ip::tcp::acceptor acceptor(ctx, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), 0));
    boost::asio::ip::tcp::socket peer(ctx);
    SoupBinClient<MyConnection> client(
            "127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()), "test1", "password", "", 0);
    acceptor.accept(peer);
    std::array<unsigned char, soupbintcp::LOGIN_REQUEST_LEN> login;
    boost::asio::read(peer, boost::asio::buffer(login));
    boost::asio::write(peer, boost::asio::buffer(bytes));

    FakeServerResult result;
    result.disconnected =
            wait_for([&]() { return !client.connection().is_connected(); }, std::chrono::milliseconds(1000));
    result.protocolErrors = client.connection().numProtocolErrors;
    result.nextSequenceNumber = client.connection().next_sequence_number();
    return result;
}

TEST(SoupBinServerTests, ClientAcceptsDataAfterLogin)
{
    // the control case for the tests below
    auto result = client_receives(concat(login_accepted_packet(), packet('S')));
    EXPECT_FALSE(result.disconnected);
    EXPECT_EQ(result.protocolErrors, 0u);
    EXPECT_EQ(result.nextSequenceNumber, 2u);
}

TEST(SoupBinServerTests, ClientRejectsPacketsOnlyAClientSends)
{
    for (char type : {'L', 'R', 'O'})
    {
        auto result = client_receives(concat(login_accepted_packet(), packet(type)));
        EXPECT_TRUE(result.disconnected) << "packet type " << type;
        EXPECT_EQ(result.protocolErrors, 1u) << "packet type " << type;
    }
}

TEST(SoupBinServerTests, ClientRejectsDataBeforeLogin)
{
    for (char type : {'S', 'U', 'Z'})
    {
        auto result = client_receives(packet(type));
        EXPECT_TRUE(result.disconnected) << "packet type " << type;
        EXPECT_EQ(result.protocolErrors, 1u) << "packet type " << type;
    }
}

TEST(SoupBinServerTests, ClientRejectsSecondLoginAnswer)
{
    auto result = client_receives(concat(login_accepted_packet(), login_accepted_packet()));
    EXPECT_TRUE(result.disconnected);
    EXPECT_EQ(result.protocolErrors, 1u);
}

TEST(SoupBinServerTests, SideSpecificOperationsThrowOnTheWrongSide)
{
    MySoupBinServer server;
    MySoupBinClient client(server.Address(), "test1", "password");
    auto& conn = client.client.connection();
    std::vector<unsigned char> data{'x'};
    // only a server sends sequenced data, accepts or rejects logins and ends sessions
    EXPECT_THROW(conn.send_sequenced(data), std::logic_error);
    EXPECT_THROW(conn.send_sequenced(1, data), std::logic_error);
    EXPECT_THROW(conn.accept_login("ABC", 1), std::logic_error);
    EXPECT_THROW(conn.reject_login('A'), std::logic_error);
    EXPECT_THROW(conn.end_session(), std::logic_error);
    // and only a client logs out
    boost::asio::io_context ctx;
    MyConnection serverSide(boost::asio::ip::tcp::socket(ctx), nullptr);
    EXPECT_THROW(serverSide.logout(), std::logic_error);
}

TEST(SoupBinServerTests, UnsequencedDataWaitsForLogin)
{
    // a server that accepts the connection but never answers the login
    boost::asio::io_context ctx;
    boost::asio::ip::tcp::acceptor acceptor(ctx, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), 0));
    boost::asio::ip::tcp::socket silent(ctx);
    SoupBinClient<MyConnection> client(
            "127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()), "test1", "password", "", 0);
    acceptor.accept(silent);
    ASSERT_TRUE(wait_for([&]() { return client.connection().is_connected(); }));
    EXPECT_FALSE(client.send_unsequenced({'x'}));
}

/***
 * A connection whose data callbacks throw
 */
class ThrowingConnection : public MyConnection
{
    public:
    ThrowingConnection(boost::asio::ip::tcp::socket socket, SoupBinConnectionOwner* parent)
            : MyConnection(std::move(socket), parent)
    {}
    ThrowingConnection(const std::string& url, const std::string& username, const std::string& password)
            : MyConnection(url, username, password, "", 0)
    {}
    void on_sequenced_data(uint64_t, const soupbintcp::sequenced_data&) override
    {
        throw std::runtime_error("sequenced data callback failed");
    }
    // not derived from std::exception
    void on_unsequenced_data(const soupbintcp::unsequenced_data&) override { throw 42; }
    void on_callback_error(const std::string& what) override
    {
        numCallbackErrors++;
        std::scoped_lock lock(errorMutex);
        lastError = what;
    }
    std::string LastError()
    {
        std::scoped_lock lock(errorMutex);
        return lastError;
    }
    std::atomic<uint32_t> numCallbackErrors = 0;

    private:
    std::mutex errorMutex;
    std::string lastError;
};

TEST(SoupBinServerTests, ClientCallbackExceptionClosesOnlyThatConnection)
{
    MySoupBinServer server;
    SoupBinClient<ThrowingConnection> failing(server.Address(), "test1", "password");
    MySoupBinClient healthy(server.Address(), "test2", "password");
    ASSERT_TRUE(wait_for(
            [&]() { return failing.connection().is_logged_in() && healthy.client.connection().is_logged_in(); }));
    send_text(server, "Hello");
    EXPECT_TRUE(wait_for([&]() { return !failing.connection().is_connected(); }));
    EXPECT_EQ(failing.connection().numCallbackErrors, 1u);
    EXPECT_EQ(failing.connection().LastError(), "sequenced data callback failed");
    // the other client, and the server, carry on
    EXPECT_TRUE(wait_for([&]() { return healthy.GetMessages().size() == 1; }));
    EXPECT_TRUE(healthy.client.connection().is_logged_in());
    EXPECT_TRUE(wait_for([&]() { return server.connection_count() == 1; }));
}

TEST(SoupBinServerTests, ServerCallbackExceptionClosesOnlyThatConnection)
{
    SoupBinServer<ThrowingConnection> server(0);
    std::string address = "127.0.0.1:" + std::to_string(server.port());
    MySoupBinClient failing(address, "test1", "password");
    MySoupBinClient healthy(address, "test2", "password");
    ASSERT_TRUE(wait_for([&]() {
        return failing.client.connection().is_logged_in() && healthy.client.connection().is_logged_in();
    }));
    // the server side callback for unsequenced data throws a non-standard exception
    EXPECT_TRUE(failing.client.send_unsequenced({'x'}));
    EXPECT_TRUE(wait_for([&]() { return !failing.client.connection().is_connected(); }));
    EXPECT_TRUE(wait_for([&]() { return server.connection_count() == 1; }));
    // the server still serves the other client
    server.send_sequenced({'o', 'k'});
    EXPECT_TRUE(wait_for([&]() { return healthy.GetMessages().size() == 1; }));
}

class ThrowingVerifier : public SoupBinLoginVerifier
{
    public:
    bool IsValid(const std::string&, const std::string&) override { throw std::runtime_error("verifier failed"); }
};

TEST(SoupBinServerTests, VerifierExceptionRejectsLogin)
{
    ThrowingVerifier verifier;
    MySoupBinServer server;
    server.set_login_verifier(&verifier);
    MySoupBinClient rejected(server.Address(), "test1", "password");
    EXPECT_TRUE(wait_for([&]() { return rejected.client.connection().rejectReason == 'A'; }));
    EXPECT_TRUE(wait_for([&]() { return server.connection_count() == 0; }));
    // the server still works
    server.set_login_verifier(nullptr);
    MySoupBinClient accepted(server.Address(), "test1", "password");
    EXPECT_TRUE(wait_for([&]() { return accepted.client.connection().is_logged_in(); }));
}

/***
 * A server side connection whose constructor throws once
 */
class FailOnceConnection : public MyConnection
{
    public:
    FailOnceConnection(boost::asio::ip::tcp::socket socket, SoupBinConnectionOwner* parent)
            : MyConnection(std::move(socket), parent)
    {
        if (failNext.exchange(false))
            throw std::runtime_error("constructor failed");
    }
    static inline std::atomic<bool> failNext = false;
};

TEST(SoupBinServerTests, ConnectionConstructorExceptionKeepsServerAccepting)
{
    FailOnceConnection::failNext = true;
    SoupBinServer<FailOnceConnection> server(0);
    std::string address = "127.0.0.1:" + std::to_string(server.port());
    // the server drops this socket when the constructor throws
    MySoupBinClient dropped(address, "test1", "password");
    EXPECT_TRUE(
            wait_for([&]() { return dropped.client.connection().status == SoupBinConnection::Status::DISCONNECTED; }));
    EXPECT_FALSE(dropped.client.connection().is_logged_in());
    // and keeps accepting
    MySoupBinClient accepted(address, "test2", "password");
    EXPECT_TRUE(wait_for([&]() { return accepted.client.connection().is_logged_in(); }));
}

TEST(SoupBinServerTests, EndedSessionCannotBeRejoined)
{
    MySoupBinServer server(0, "ABC");
    MySoupBinClient client(server.Address(), "test1", "password");
    ASSERT_TRUE(wait_for([&]() { return client.client.connection().is_logged_in(); }));
    EXPECT_TRUE(server.end_session());
    EXPECT_TRUE(wait_for([&]() { return !client.client.connection().is_connected(); }));
    EXPECT_EQ(server.session_id(), "");
    // neither the ended session nor "the current session" is available until a new one starts
    MySoupBinClient sameSession(server.Address(), "test1", "password", "ABC", 1);
    EXPECT_TRUE(wait_for([&]() { return sameSession.client.connection().rejectReason == 'S'; }));
    MySoupBinClient anySession(server.Address(), "test1", "password", "", 1);
    EXPECT_TRUE(wait_for([&]() { return anySession.client.connection().rejectReason == 'S'; }));
    // and nothing can be added to it
    EXPECT_FALSE(server.send_sequenced({'x'}));
    EXPECT_FALSE(server.end_session());
}

TEST(SoupBinServerTests, NewSessionStartsNumberingAgain)
{
    MySoupBinServer server(0, "ABC");
    send_text(server, "Old1");
    send_text(server, "Old2");
    server.end_session();
    server.start_session("DEF");
    EXPECT_EQ(server.session_id(), "DEF");
    // asking for everything from 1 gets the new session's messages only
    MySoupBinClient client(server.Address(), "test1", "password", "", 1);
    ASSERT_TRUE(wait_for([&]() { return client.client.connection().is_logged_in(); }));
    EXPECT_EQ(client.GetSessionId(), "DEF");
    EXPECT_EQ(client.GetCurrentSequenceNo(), 1u);
    EXPECT_TRUE(server.send_sequenced({'N', 'e', 'w', '1'}));
    EXPECT_TRUE(wait_for([&]() { return client.GetMessages().size() == 1; }));
    EXPECT_EQ(client.GetMessage(1), "New1");
    // the old session is still refused by name
    MySoupBinClient oldSession(server.Address(), "test1", "password", "ABC", 1);
    EXPECT_TRUE(wait_for([&]() { return oldSession.client.connection().rejectReason == 'S'; }));
}

TEST(SoupBinServerTests, StartSessionEndsTheCurrentOne)
{
    MySoupBinServer server(0, "ABC");
    MySoupBinClient client(server.Address(), "test1", "password");
    ASSERT_TRUE(wait_for([&]() { return client.client.connection().is_logged_in(); }));
    server.start_session("DEF");
    EXPECT_TRUE(wait_for([&]() { return client.client.connection().endOfSession.load(); }));
    EXPECT_TRUE(wait_for([&]() { return !client.client.connection().is_connected(); }));
}

TEST(SoupBinServerTests, ClientRejoinsTheNextSessionAfterEndOfSession)
{
    MySoupBinServer server(0, "ABC");
    MySoupBinClient client(server.Address(), "test1", "password");
    ASSERT_TRUE(wait_for([&]() { return client.client.connection().is_logged_in(); }));
    send_text(server, "Old1");
    ASSERT_TRUE(wait_for([&]() { return client.GetMessages().size() == 1; }));
    server.start_session("DEF");
    ASSERT_TRUE(wait_for([&]() { return !client.client.connection().is_connected(); }));
    // the client forgot the ended session and is ready for the next one from its start
    std::string session = client.GetSessionId();
    uint64_t next = client.GetCurrentSequenceNo();
    EXPECT_EQ(session, "");
    EXPECT_EQ(next, 1u);
    send_text(server, "New1");
    // reconnecting with what it holds joins the new session and replays it
    MySoupBinClient again(server.Address(), "test1", "password", session, next);
    EXPECT_TRUE(wait_for([&]() { return again.GetMessages().size() == 1; }));
    EXPECT_EQ(again.GetSessionId(), "DEF");
    EXPECT_EQ(again.GetMessage(1), "New1");
}

TEST(SoupBinServerTests, SessionIdsAreValidatedAndNeverReused)
{
    EXPECT_THROW(MySoupBinServer(0, ""), std::invalid_argument);
    EXPECT_THROW(MySoupBinServer(0, "ELEVENCHARS"), std::invalid_argument);
    EXPECT_THROW(MySoupBinServer(0, "A-B"), std::invalid_argument);
    MySoupBinServer server(0, "ABC");
    EXPECT_THROW(server.start_session("ABC"), std::invalid_argument); // the current one
    server.start_session("DEF");
    EXPECT_THROW(server.start_session("ABC"), std::invalid_argument); // an ended one
    EXPECT_THROW(server.start_session("TOOLONGNAME"), std::invalid_argument);
    EXPECT_EQ(server.session_id(), "DEF");
    // padding around an id is not part of it
    server.start_session("  GHI ");
    EXPECT_EQ(server.session_id(), "GHI");
}

TEST(SoupBinServerTests, CredentialsAreCaseInsensitive)
{
    PasswordVerifier verifier;
    MySoupBinServer server;
    server.set_login_verifier(&verifier);
    // spec 2.3.1: username and password are case-insensitive
    MySoupBinClient upper(server.Address(), "TEST1", "SECRET");
    EXPECT_TRUE(wait_for([&]() { return upper.client.connection().is_logged_in(); }));
    MySoupBinClient mixed(server.Address(), "Test1", "sEcReT");
    EXPECT_TRUE(wait_for([&]() { return mixed.client.connection().is_logged_in(); }));
    MySoupBinClient wrong(server.Address(), "TEST1", "SECRET1");
    EXPECT_TRUE(wait_for([&]() { return wrong.client.connection().rejectReason == 'A'; }));
}

TEST(SoupBinServerTests, CredentialVerifierChecksLengths)
{
    CredentialVerifier verifier;
    EXPECT_THROW(verifier.add_user("toolong", "pw"), std::invalid_argument);
    EXPECT_THROW(verifier.add_user("user", "elevenchars"), std::invalid_argument);
    verifier.add_user("user", "tenchars10");
    EXPECT_TRUE(verifier.IsValid("USER", "TENCHARS10"));
    EXPECT_FALSE(verifier.IsValid("other", "tenchars10"));
}

TEST(SoupBinServerTests, IEqualsIgnoresCaseOnly)
{
    EXPECT_TRUE(soupbin_iequals("Secret", "sECRET"));
    EXPECT_FALSE(soupbin_iequals("Secret", "Secret "));
    EXPECT_FALSE(soupbin_iequals("abc", "abd"));
    EXPECT_TRUE(soupbin_iequals("", ""));
}

TEST(SoupBinServerTests, ServerGreetsNewConnectionsFirst)
{
    MySoupBinServer server;
    server.set_debug_greeting("HOST1");
    // connect by hand, without logging in, as the spec's example does
    boost::asio::io_context ctx;
    boost::asio::ip::tcp::socket skt(ctx);
    skt.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), server.port()));
    std::array<unsigned char, 3 + 5> wire{};
    size_t received = 0;
    boost::asio::async_read(skt, boost::asio::buffer(wire),
            [&](boost::system::error_code ec, std::size_t n) { received = ec ? 0 : n; });
    ctx.run_for(std::chrono::seconds(2)); // fail quickly, not at the server's idle timeout
    ASSERT_EQ(received, wire.size());
    soupbintcp::debug_packet greeting(wire.data());
    EXPECT_EQ(greeting.message_type, '+');
    EXPECT_EQ(greeting.text(), "HOST1");
}

TEST(SoupBinServerTests, GreetingDoesNotDisturbLogin)
{
    MySoupBinServer server;
    server.set_debug_greeting("HOST1");
    MySoupBinClient client(server.Address(), "test1", "password");
    EXPECT_TRUE(wait_for([&]() { return client.client.connection().is_logged_in(); }));
    EXPECT_EQ(client.client.connection().GetDebugTexts(), std::vector<std::string>{"HOST1"});
    EXPECT_EQ(client.client.connection().numProtocolErrors, 0u);
}

TEST(SoupBinServerTests, DebugPacketsTravelBothWays)
{
    MySoupBinServer server;
    MySoupBinClient client(server.Address(), "test1", "password");
    ASSERT_TRUE(wait_for([&]() { return client.client.connection().is_logged_in(); }));
    EXPECT_TRUE(client.client.send_debug("from client"));
    EXPECT_TRUE(wait_for([&]() { return server.GetDebugTexts() == std::vector<std::string>{"from client"}; }));
    server.send_debug("from server");
    EXPECT_TRUE(wait_for(
            [&]() { return client.client.connection().GetDebugTexts() == std::vector<std::string>{"from server"}; }));
    // debug packets are not data: the sequence number does not move
    EXPECT_EQ(client.GetCurrentSequenceNo(), 1u);
    EXPECT_TRUE(client.client.connection().is_logged_in());
}

TEST(SoupBinServerTests, SendDebugNeedsAnOpenSocket)
{
    MySoupBinServer server;
    MySoupBinClient client(server.Address(), "test1", "password");
    ASSERT_TRUE(wait_for([&]() { return client.client.connection().is_logged_in(); }));
    client.client.connection().logout();
    ASSERT_TRUE(wait_for([&]() { return !client.client.connection().is_connected(); }));
    EXPECT_FALSE(client.client.send_debug("too late"));
}

/***
 * A client connection that leaves the session and sequence number to the library's defaults
 */
class DefaultsConnection : public SoupBinConnection
{
    public:
    DefaultsConnection(const std::string& url, const std::string& username, const std::string& password)
            : SoupBinConnection(url, username, password)
    {}
    DefaultsConnection(boost::asio::ip::tcp::socket socket, SoupBinConnectionOwner* parent)
            : SoupBinConnection(std::move(socket), parent)
    {}
    void on_sequenced_data(uint64_t, const soupbintcp::sequenced_data&) override { received++; }
    std::atomic<uint32_t> received = 0;
};

TEST(SoupBinServerTests, DefaultLoginReplaysTheWholeSession)
{
    MySoupBinServer server;
    send_text(server, "Old1");
    send_text(server, "Old2");
    // no sequence number given: the client asks for 1, the spec's usual first login, and gets both
    SoupBinClient<DefaultsConnection> client(server.Address(), "test1", "password");
    EXPECT_TRUE(wait_for([&]() { return client.connection().received == 2u; }));
    EXPECT_EQ(client.connection().next_sequence_number(), 3u);
}

TEST(SoupBinServerTests, ClientRejectsFieldsThatWouldBeCutOff)
{
    MySoupBinServer server;
    using Client = SoupBinClient<MyConnection>;
    EXPECT_THROW(Client(server.Address(), "user007", "pw", "", 1), std::invalid_argument);
    EXPECT_THROW(Client(server.Address(), "user", "password11!", "", 1), std::invalid_argument);
    EXPECT_THROW(Client(server.Address(), "user", "pw", "SESSION0011", 1), std::invalid_argument);
    EXPECT_EQ(server.connection_count(), 0u);
}

TEST(SoupBinServerTests, CredentialsThatFillTheirFieldsArriveWhole)
{
    CredentialVerifier verifier;
    verifier.add_user("user06", "password10");
    MySoupBinServer server;
    server.set_login_verifier(&verifier);
    MySoupBinClient client(server.Address(), "user06", "password10");
    EXPECT_TRUE(wait_for([&]() { return client.client.connection().is_logged_in(); }));
}
