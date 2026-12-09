#include "Socket.h"
#include "WriteAll.h"
#include <iostream>
#include <sys/socket.h>
#include <sys/time.h>

Socket::Socket(const std::string& ip, uint16_t port)
    : endpoint(asio::ip::make_address(ip), port), socket(io_context) {
    try {
        socket.connect(endpoint);
        const int fd = socket.native_handle();
        timeval timeout{};
        timeout.tv_sec = 10;
        timeout.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#ifdef SO_NOSIGPIPE
        int noSigPipe = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
#endif
    } catch (const std::exception& e) {
        std::cerr << "Error connecting to endpoint: " << e.what() << std::endl;
        throw;
    }
}

Socket::~Socket()
{
}

void Socket::sendData(const std::string& data) {
    vectorwarp::writeAll(socket, data);
}
