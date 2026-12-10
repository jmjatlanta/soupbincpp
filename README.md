# soupbincpp

[![CI](https://github.com/jmjatlanta/soupbincpp/actions/workflows/ci.yml/badge.svg)](https://github.com/jmjatlanta/soupbincpp/actions/workflows/ci.yml)

A C++17 client and server library for **SoupBinTCP 4.0**, the session layer NASDAQ uses to carry
ITCH and OUCH. It handles framing, login, heartbeats, sequenced delivery and replay after a
reconnect. Your application sends and receives the message payloads.

It is built on Boost.Asio. Each connection runs on its own strand, and the library is tested
under ThreadSanitizer, AddressSanitizer and UndefinedBehaviorSanitizer on every commit.

It started as part of an ITCH/OUCH project and is now used in exchange simulation work.
The protocol is defined in the
[SoupBinTCP 4.0 specification](https://www.nasdaq.com/docs/SoupBinTCP%204.0.pdf).

## Protocol coverage

| Feature | Status |
|---|---|
| All packet types: debug, login accepted/rejected, sequenced and unsequenced data, heartbeats, end of session, login, logout | ✅ Supported |
| Big-endian lengths and sequence numbers; malformed or unknown packets close the connection | ✅ Supported |
| Each side accepts only the packets the other side may send, in the right state (no data before login, one login per connection); anything else closes the connection | ✅ Supported |
| Only the server sends sequenced data; unsequenced data only after Login Accepted | ✅ Supported (enforced on both send and receive) |
| Login with username and password (pluggable `SoupBinLoginVerifier`) | ✅ Supported |
| A new client asks for sequence number 1 by default, replaying the whole session (spec 1.2) | ✅ Supported (pass 0 to start with the next message) |
| Usernames, passwords and sessions too long for their fields are refused, not cut off | ✅ Supported (the client constructor throws `std::invalid_argument`) |
| Username and password are case-insensitive | ✅ Supported with the provided `CredentialVerifier`; a custom verifier should compare with `soupbin_iequals()` |
| Login rejected, *not authorized* (`A`) or *session not available* (`S`) | ✅ Supported |
| Replay of sequenced messages from a requested sequence number, with no gap or duplicate against live messages | ✅ Supported |
| Client tracks the session and next sequence number itself; unsequenced data is not counted | ✅ Supported |
| Requested sequence number 0, or past the end, starts with the next message generated | ✅ Supported (the spec's "most recently generated message" is read as the next one) |
| Logout request | ✅ Supported |
| Debug packets from either side at any time, including a greeting to each new connection (the spec's host name example) | ✅ Supported |
| End of Session ends the session for good: no rejoining it, and the next session starts again at 1 | ✅ Supported |
| Heartbeat after one second with nothing sent, once logged in | ✅ Supported (interval configurable) |
| Close the connection after 15 s with nothing received | ✅ Supported (timeout configurable, or off) |
| Text fields padded with spaces: username and password on the right, sessions on the left | ✅ Supported (NUL padding from older peers is still read correctly) |
| Bounded message store | ⚠️ The server keeps every sequenced message in memory until the session ends |

## Requirements

- A C++17 compiler (tested with GCC and Clang on Ubuntu 24.04, and Apple Clang)
- CMake 3.25 or newer
- Boost 1.83 or newer (headers only: Asio)
- GoogleTest, downloaded automatically for the tests

## Building

The project uses CMake presets:

```sh
cmake --preset debug          # or release, tsan, asan
cmake --build --preset debug
ctest --preset debug
```

| Preset | What it builds |
|---|---|
| `debug` / `release` | The normal builds |
| `tsan` | Debug with ThreadSanitizer |
| `asan` | Debug with AddressSanitizer and UndefinedBehaviorSanitizer |

Options:

| Option | Default | Meaning |
|---|---|---|
| `SOUPBIN_BUILD_TESTS` | ON when top level | Build the GoogleTest suite |
| `SOUPBIN_BUILD_EXAMPLES` | ON when top level | Build `examples/quickstart.cpp` |
| `SOUPBIN_WARNINGS_AS_ERRORS` | OFF | Turn `-Wall -Wextra -Wpedantic` warnings into errors (CI turns it on) |
| `SOUPBIN_SANITIZER` | empty | Sanitizers to build with, e.g. `thread` or `address,undefined` |

## Using it in your project

Add it with `FetchContent` (or `add_subdirectory`) and link the target:

```cmake
include(FetchContent)
FetchContent_Declare(soupbincpp
    GIT_REPOSITORY https://github.com/jmjatlanta/soupbincpp.git
    GIT_TAG main)
FetchContent_MakeAvailable(soupbincpp)

target_link_libraries(my_app PRIVATE soupbincpp::soupbincpp)
```

Tests and examples are not built when the library is included this way. Its warning flags
are not passed on to your code either.

## Example

Derive from `SoupBinConnection` and override the `on_*` callbacks you need. The same class can
serve both sides: `SoupBinServer` creates one for each accepted socket, and `SoupBinClient`
owns one that connects out. This is a shortened version of
[`examples/quickstart.cpp`](examples/quickstart.cpp), which CI builds and runs:

```cpp
#include "soup_bin_client.h"
#include "soup_bin_server.h"
#include <iostream>

class Subscriber : public SoupBinConnection
{
    public:
    Subscriber(const std::string& url, const std::string& user, const std::string& password)
            : SoupBinConnection(url, user, password)
    {}
    Subscriber(boost::asio::ip::tcp::socket socket, SoupBinConnectionOwner* owner)
            : SoupBinConnection(std::move(socket), owner)
    {}

    protected:
    // the connection counts sequence numbers itself and passes each message's number in
    void on_sequenced_data(uint64_t sequenceNumber, const soupbintcp::sequenced_data& msg) override
    {
        auto payload = msg.get_message();
        std::cout << "#" << sequenceNumber << ": " << std::string(payload.begin(), payload.end()) << '\n';
    }
};

int main()
{
    SoupBinServer<Subscriber> server(0, "DEMO"); // port 0: the OS picks one
    SoupBinClient<Subscriber> client("127.0.0.1:" + std::to_string(server.port()), "user", "secret");

    // ... once client.connection().is_logged_in():
    std::string text = "hello";
    server.send_sequenced(std::vector<unsigned char>(text.begin(), text.end()));
}
```

Things to know:

- **Login:** without a verifier the server accepts every login. To check credentials, use
  `CredentialVerifier` (call `add_user(name, password)` for each user), or pass your own
  `SoupBinLoginVerifier` to `server.set_login_verifier(&verifier)`. The spec makes usernames and
  passwords case-insensitive, so `CredentialVerifier` ignores case, and a custom verifier should
  compare with `soupbin_iequals()`.
- **State:** `is_connected()` is true while the socket is open; `is_logged_in()` once the login has
  been accepted. After Login Accepted the connection records the session (`get_session_id()`) and
  counts sequenced messages (`next_sequence_number()`). Unsequenced data is not counted.
- **First login:** a client asks for sequence number 1 unless told otherwise, so it receives the
  whole session; pass 0 to start with the next message. A username over 6 characters, a password
  over 10 or a session over 10 makes the client constructor throw `std::invalid_argument`, instead
  of sending a login the server would read differently.
- **Reconnecting:** create a new client with the old connection's `get_session_id()` and
  `next_sequence_number()`. The server replays everything from there, then carries on with live
  messages. After End of Session the client has already cleared its session and reset its next
  sequence number to 1, so the same recipe joins the next session from its start.
- **Sending:** `send_unsequenced()` returns `false` and sends nothing until the login has been
  accepted. Server-only operations (`send_sequenced`, `accept_login`, `reject_login`, `end_session`)
  throw `std::logic_error` on a client connection, and `logout` throws on a server-side one.
- **Debug packets:** `send_debug(text)` on a client or connection, or `server.send_debug(text)` to
  every open connection, at any time, before or after login. `server.set_debug_greeting(text)`
  sends one to each new connection as soon as it is accepted, for example the host name, so someone
  connecting by hand can check they reached the right server. Received ones go to `on_debug`, which
  ignores them by default, as the spec asks.
- **Protocol errors:** a packet from the wrong side or at the wrong time closes the connection.
  Override `on_protocol_error(reason)` to log why.
- **Exceptions in your code:** if an `on_*` callback throws, that connection closes and
  `on_callback_error(what)` reports it; the process and every other connection carry on. A login
  verifier that throws rejects the login, and a connection constructor that throws drops that socket.
- **Keeping messages:** the library stores nothing on the client. Override `on_sequenced_data` if
  you want a log. The server keeps every sequenced message of the current session for replay, and
  drops them when the session ends.
- **Heartbeat timing:** call `set_heartbeat_timing(interval, idleTimeout)` from your connection's
  constructor to change the 1 s heartbeat interval or the 15 s idle timeout.
- **Logging out:** `client.connection().logout()` asks the server to close the connection.
- **Sessions:** `server.end_session()` sends End of Session to every logged-in client and ends the
  session for good; until `server.start_session("NEXT")` every login is rejected with `S`.
  `start_session` also ends a current session first. Session ids are 1 to 10 letters and digits,
  and a server never reuses one, so clients of an ended session can't rejoin it by mistake.
  `send_sequenced` returns `false` between sessions.

## Design

**Threading.** A server runs one I/O thread. Its own state (connections, stored messages, the next
sequence number) is only touched on a server strand, and each connection has its own strand, so
no locks are needed on the hot path. A client runs its own I/O thread. Public send methods can be
called from any thread: they post work to the right strand. Heartbeats and idle checks use an
Asio timer on the connection's own strand, so they need no extra thread or lock.

**Replay without gaps.** When a client logs in, the server queues the replay and subscribes the
connection in one step on the server strand. A message sent at the same moment is ordered either
before the replay or after the subscription, so it is never missed or sent twice. The
`ReplayAndLiveMessagesStayInOrder` test checks this.

**Lifetime.** Callbacks are virtual, so no thread may call them while the derived object is still
being built or already partly destroyed. The objects that own connections take care of this:

- `SoupBinClient` starts its connection only after it is fully constructed, and stops it in its
  destructor.
- `SoupBinServer` stops its I/O thread before it stops its connections.
- Server-side connections are held by `shared_ptr`, and each pending handler keeps its
  connection alive. The server can therefore drop a closed connection right away.

**Untrusted input.** Packet lengths are checked before any read. A zero length, an impossible
length or an unknown packet type closes the connection instead of desynchronising the stream.
Field reads past the end of a short packet return empty values instead of reading out of bounds.

## Tests

There are 69 GoogleTest cases plus the quickstart example. They cover packet encoding (byte
order, space padding, truncation, short packets, oversized payloads) and end-to-end behaviour over real sockets:
session and sequence tracking, heartbeats (only once logged in, and skipped while data flows), idle timeouts on both sides, login checks, replay after a reconnect, logout, debug packets, ending and starting sessions, packets from the wrong side or at the wrong time, exceptions thrown from callbacks, malformed input and
shutdown while clients are connected.

CI runs the suite with GCC and Clang in debug, release, TSan and ASan/UBSan builds, with warnings
as errors. A separate job checks formatting with clang-format.

## License

MIT, see [LICENSE](LICENSE).
