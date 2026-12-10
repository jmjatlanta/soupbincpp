// A server and a client in one process: the client logs in, receives three
// sequenced messages, then logs out. This file is the README's usage example.
#include "soup_bin_client.h"
#include "soup_bin_server.h"
#include <chrono>
#include <iostream>
#include <thread>

// Override the on_* callbacks you care about. They run on the connection's strand.
class Subscriber : public SoupBinConnection
{
    public:
    // client side constructor, used by SoupBinClient
    Subscriber(const std::string& url, const std::string& user, const std::string& password)
            : SoupBinConnection(url, user, password)
    {}
    // server side constructor, used by SoupBinServer for each accepted socket
    Subscriber(boost::asio::ip::tcp::socket socket, SoupBinConnectionOwner* owner)
            : SoupBinConnection(std::move(socket), owner)
    {}

    std::atomic<bool> loggedIn = false;
    std::atomic<int> received = 0;

    protected:
    void on_login_accepted(const soupbintcp::login_accepted& msg) override
    {
        SoupBinConnection::on_login_accepted(msg);
        // the server says which sequence number comes next; count from there
        nextSeq = msg.get_int(soupbintcp::login_accepted::SEQUENCE_NUMBER);
        std::cout << "logged in to session " << soupbin_trim(msg.get_string(soupbintcp::login_accepted::SESSION))
                  << '\n';
        loggedIn = true;
    }
    void on_sequenced_data(const soupbintcp::sequenced_data& msg) override
    {
        auto payload = msg.get_message();
        std::cout << "#" << get_next_seq() << ": " << std::string(payload.begin(), payload.end()) << '\n';
        ++received;
    }
};

int main()
{
    // port 0 lets the OS choose a free port
    SoupBinServer<Subscriber> server(0, "DEMO");
    SoupBinClient<Subscriber> client("127.0.0.1:" + std::to_string(server.port()), "user", "secret");

    while (!client.connection().loggedIn)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

    for (std::string text : {"first", "second", "third"})
        server.send_sequenced(std::vector<unsigned char>(text.begin(), text.end()));

    while (client.connection().received < 3)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    client.connection().logout();
    return 0;
}
