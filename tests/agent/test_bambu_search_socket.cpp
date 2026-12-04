#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/JusPrin/Printers/BambuSearchSocket.hpp"

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

using Slic3r::GUI::JusPrin::nudge_socket;
using Slic3r::GUI::JusPrin::udp_socket_on_port;

namespace {

// A UDP socket on the loopback address, on a port the system picks.
struct LoopbackSocket
{
    int         descriptor{::socket(AF_INET, SOCK_DGRAM, 0)};
    sockaddr_in address{};

    LoopbackSocket()
    {
        address.sin_family      = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::bind(descriptor, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
        socklen_t size = sizeof(address);
        REQUIRE(::getsockname(descriptor, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    }
    ~LoopbackSocket() { ::close(descriptor); }

    int port() const { return ntohs(address.sin_port); }
};

} // namespace

TEST_CASE("This process's UDP socket is found by the port it is bound to", "[BambuSearchSocket]")
{
    int port = 0;
    {
        const LoopbackSocket socket;
        port = socket.port();
        CHECK(udp_socket_on_port(port) == socket.descriptor);
    }
    CHECK(udp_socket_on_port(port) == -1);
}

TEST_CASE("A TCP socket on the port is not taken for the UDP one", "[BambuSearchSocket]")
{
    const int   listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family      = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    socklen_t size = sizeof(address);
    REQUIRE(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);

    CHECK(udp_socket_on_port(ntohs(address.sin_port)) == -1);
    ::close(listener);
}

TEST_CASE("A nudge leaves a waiting message for the socket's owner to read", "[BambuSearchSocket]")
{
    const LoopbackSocket socket;
    const char           sent[] = "announcement";
    REQUIRE(::sendto(socket.descriptor, sent, sizeof(sent), 0, reinterpret_cast<const sockaddr*>(&socket.address),
                     sizeof(socket.address)) == static_cast<ssize_t>(sizeof(sent)));

    // The message reaches the socket a moment after sendto returns.
    pollfd waiting{socket.descriptor, POLLIN, 0};
    REQUIRE(::poll(&waiting, 1, 5000) == 1);

    nudge_socket(socket.descriptor);
    nudge_socket(socket.descriptor);

    char          received[64] = {};
    const ssize_t size         = ::recvfrom(socket.descriptor, received, sizeof(received), MSG_DONTWAIT, nullptr, nullptr);
    CHECK(size == static_cast<ssize_t>(sizeof(sent)));
    CHECK(std::string(received) == sent);
}

TEST_CASE("A nudge on a socket with nothing waiting returns at once", "[BambuSearchSocket]")
{
    const LoopbackSocket socket;
    nudge_socket(socket.descriptor);
    SUCCEED("did not wait");
}
#endif
