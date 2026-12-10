#pragma once
#include "soup_bin_connection.h"
#include <utility>

/***
 * A SoupBin client: owns a connection and manages its lifetime.
 * The connection is started once fully constructed, and stopped before it is destroyed,
 * so its callbacks never run on a partly built or partly destroyed object.
 * @tparam CONNECTION a class derived from SoupBinConnection, overriding the on_* callbacks
*/
template<typename CONNECTION>
class SoupBinClient
{
    public:
    /***
     * @param args passed to the CONNECTION client constructor (url, username, password, sessionId, nextSequenceNo)
     */
    template<typename... ARGS>
    explicit SoupBinClient(ARGS&&... args) : conn(std::forward<ARGS>(args)...)
    {
        conn.start();
    }
    ~SoupBinClient() { conn.stop(); }
    SoupBinClient(const SoupBinClient&) = delete;
    SoupBinClient& operator=(const SoupBinClient&) = delete;

    /***
     * @returns false, and sends nothing, until the login has been accepted
     */
    bool send_unsequenced(const std::vector<unsigned char>& bytes) { return conn.send_unsequenced(bytes); }

    CONNECTION& connection() { return conn; }
    const CONNECTION& connection() const { return conn; }

    protected:
    CONNECTION conn;
};
