#include "BambuSearchSocket.hpp"

#ifndef _WIN32
#include <algorithm>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace Slic3r::GUI::JusPrin {

int udp_socket_on_port(int port)
{
#ifndef _WIN32
    for (int fd = 0; fd < std::min(getdtablesize(), 4096); ++fd) {
        sockaddr_in address{};
        socklen_t   size      = sizeof(address);
        int         type      = 0;
        socklen_t   type_size = sizeof(type);
        if (getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) == 0 && address.sin_family == AF_INET &&
            ntohs(address.sin_port) == port && getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_size) == 0 && type == SOCK_DGRAM)
            return fd;
    }
#else
    (void) port;
#endif
    return -1;
}

void nudge_socket(int descriptor)
{
#ifndef _WIN32
    char byte = 0;
    ::recvfrom(descriptor, &byte, sizeof(byte), MSG_PEEK | MSG_DONTWAIT, nullptr, nullptr);
#else
    (void) descriptor;
#endif
}

} // namespace Slic3r::GUI::JusPrin
