/**
 * NXSocketRuntime - libnx socket lifecycle owned by HxNXRuntime.
 *
 * This file implements the socket lifecycle owned by HxNXRuntime, which keeps the socket
 * available for the whole hxcpp run and closes it on every exit path that goes
 * through exit() (normal return, Haxe exception caught by the crash handler, etc.).
 *
 * It also manages the nxlink connection: nxlinkConnectToHost() is called
 * through the linker's --wrap support, so the descriptor it opens is tracked
 * and closed on exit. Nothing else in the application has to change. The close
 * is defensive: an fd that was already closed (or reused for something else)
 * is left alone, and calling it more than once is harmless.
 */

#include "NXSocketRuntime.h"

#include <switch.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/iosupport.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <stdlib.h>

namespace
{
    // True only when this module called socketInitializeDefault() itself.
    bool g_ownsSocket = false;
    bool g_atexitRegistered = false;

    // Descriptor returned by nxlinkConnectToHost(), or -1 when there is none.
    int g_nxlinkFd = -1;

    void nxSocketExitThunk(void)
    {
        nx_socket_runtime_exit();
    }

    /*
     * Returns true when `fd` is still the TCP socket that nxlink opened. The
     * check exists because the application (or libnx itself) may have closed
     * the descriptor already, and the number may have been reused for an
     * unrelated file. Closing that one would corrupt the program.
     */
    bool nxSocketIsNxlink(int fd)
    {
        if (fd < 0)
            return false;

        struct sockaddr_in peer;
        socklen_t peerLen = sizeof(peer);

        if (getpeername(fd, (struct sockaddr *) &peer, &peerLen) != 0)
            return false;

        if (peer.sin_family != AF_INET)
            return false;

        if (peer.sin_port != htons((u16) NXLINK_CLIENT_PORT))
            return false;

        if (__nxlink_host.s_addr != 0 &&
            peer.sin_addr.s_addr != __nxlink_host.s_addr)
            return false;

        return true;
    }

    void nxCloseNxlinkFd(int fd)
    {
        if (!nxSocketIsNxlink(fd))
            return;

        // Best effort: wakes the host side even if another descriptor (the
        // stdout/stderr dup2) still references the same socket.
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
}

extern "C" void nx_socket_runtime_init(void)
{
    if (!g_atexitRegistered)
    {
        // Registered before main() so it also runs when hxcpp ends through an
        // uncaught Haxe exception: the wrapper catches it, returns, and the C
        // runtime calls exit().
        if (atexit(nxSocketExitThunk) == 0)
            g_atexitRegistered = true;
    }

    if (g_ownsSocket)
        return;

    // Somebody else already owns the bsd/soc device (a custom wrapper, a
    // library, ...). Never initialize it twice.
    if (FindDevice("soc:") != -1)
        return;

    if (R_SUCCEEDED(socketInitializeDefault()))
        g_ownsSocket = true;
}

extern "C" void nx_socket_runtime_track_nxlink(int fd)
{
    g_nxlinkFd = fd;
}

extern "C" void nx_socket_runtime_close_nxlink(void)
{
    if (g_nxlinkFd < 0)
        return;

    int fd = g_nxlinkFd;
    g_nxlinkFd = -1;

    nxCloseNxlinkFd(fd);

    /*
     * nxlinkConnectToHost() dup2()s its socket onto stdout/stderr, so the
     * connection survives even when the original descriptor is gone. Release
     * those references too, but only while they still point at the nxlink
     * socket: the application may have replaced or closed them.
     *
     * /dev/null is not reopened here. This function also runs from an
     * atexit() handler, after the application may have unmounted the device
     * `defaultDevice` points at (Lime unmounts romfs before exiting). A path
     * without a device prefix resolves through that stale index, and newlib's
     * open() dereferences the now empty devoptab slot without checking it,
     * turning a clean exit into a data abort. Closing the descriptors releases
     * the socket references, which is the only thing this function needs.
     */
    for (int target = STDOUT_FILENO; target <= STDERR_FILENO; ++target)
    {
        if (nxSocketIsNxlink(target))
            close(target);
    }
}

extern "C" void nx_socket_runtime_exit(void)
{
    // Idempotent: safe when called by atexit() and again by the crash handler.
    nx_socket_runtime_close_nxlink();

    if (!g_ownsSocket)
        return;

    g_ownsSocket = false;

    // A legacy wrapper or another code may have called socketExit() already; in that case the
    // device is gone and there is nothing left to close.
    if (FindDevice("soc:") != -1)
        socketExit();
}

/*
 * nxlink lifecycle. Libnx's nxlinkConnectToHost() creates a socket, dup2()s it
 * onto stdout/stderr and never closes it (its header says the application must
 * close() the descriptor). HxNXRuntime provides the function instead, with the
 * same behaviour plus tracking, so the connection is released on exit without
 * the application doing anything. The runtime archive is linked before -lnx,
 * so this definition is the one used and libnx's member is never pulled.
 */
extern "C" int nxlinkConnectToHost(bool redirStdout, bool redirStderr)
{
    // A second connect replaces the old descriptor; release it first instead
    // of leaking it.
    nx_socket_runtime_close_nxlink();

    if (__nxlink_host.s_addr == 0)
    {
        errno = ENETUNREACH;
        return -1;
    }

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0)
        return -1;

    // Non-blocking connect with a short timeout, like libnx does.
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags == -1)
    {
        close(sock);
        return -1;
    }

    if (fcntl(sock, F_SETFL, flags | O_NONBLOCK) != 0)
    {
        close(sock);
        return -1;
    }

    struct sockaddr_in server;
    memset(&server, 0, sizeof(server));
    server.sin_family = AF_INET;
    server.sin_addr = __nxlink_host;
    server.sin_port = htons((u16) NXLINK_CLIENT_PORT);

    int rc = connect(sock, (struct sockaddr *) &server, sizeof(server));
    if (rc != 0 && errno != EINPROGRESS)
    {
        close(sock);
        return -1;
    }

    if (rc != 0)
    {
        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLOUT;
        pfd.revents = 0;

        int ready = poll(&pfd, 1, 1000);
        if (ready <= 0 || !(pfd.revents & POLLOUT))
        {
            close(sock);
            if (ready == 0)
                errno = ETIMEDOUT;
            return -1;
        }
    }

    if (fcntl(sock, F_SETFL, flags & ~O_NONBLOCK) != 0)
    {
        close(sock);
        return -1;
    }

    if (redirStdout)
    {
        fflush(stdout);
        dup2(sock, STDOUT_FILENO);
    }

    if (redirStderr)
    {
        fflush(stderr);
        dup2(sock, STDERR_FILENO);
    }

    g_nxlinkFd = sock;
    return sock;
}
