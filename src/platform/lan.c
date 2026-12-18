/* UDP sockets for Wi-Fi LAN play. No SDL: plain BSD sockets / Winsock. */
#include "platform/lan.h"

#include <string.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

void nw_lan_startup(void)
{
#ifdef _WIN32
    static bool started;
    if (!started) {
        WSADATA data;
        started = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
#endif
}

void nw_lan_cleanup(void)
{
#ifdef _WIN32
    WSACleanup();
#endif
}

bool nw_lan_open(NwLanSocket *s, uint16_t port)
{
    if (!s) {
        return false;
    }
    nw_lan_startup();
    s->fd = NW_LAN_INVALID;
    s->port = port;
    NwLanFd fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd == NW_LAN_INVALID) {
        return false;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
#ifdef _WIN32
        closesocket(fd);
#else
        close(fd);
#endif
        return false;
    }
#ifdef _WIN32
    u_long nonblock = 1;
    ioctlsocket(fd, FIONBIO, &nonblock);
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
#endif
    s->fd = fd;
    return true;
}

void nw_lan_close(NwLanSocket *s)
{
    if (!s || s->fd == NW_LAN_INVALID) {
        return;
    }
#ifdef _WIN32
    closesocket(s->fd);
#else
    close(s->fd);
#endif
    s->fd = NW_LAN_INVALID;
}

bool nw_lan_send(NwLanSocket *s, const char *addr, uint16_t port, const void *data, size_t len)
{
    if (!s || s->fd == NW_LAN_INVALID || !data || len == 0 || len > 65535) {
        return false;
    }
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    if (!addr || !addr[0]) {
        dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    } else if (inet_pton(AF_INET, addr, &dst.sin_addr) != 1) {
        return false;
    }
    int sent;
#ifdef _WIN32
    sent = sendto(s->fd, (const char *)data, (int)len, 0, (struct sockaddr *)&dst, sizeof(dst));
#else
    sent = (int)sendto(s->fd, data, len, 0, (struct sockaddr *)&dst, sizeof(dst));
#endif
    return sent == (int)len;
}

int nw_lan_recv(NwLanSocket *s, void *buf, size_t cap, char *addr, size_t addr_cap, uint16_t *port)
{
    if (!s || s->fd == NW_LAN_INVALID || !buf || cap == 0) {
        return -1;
    }
    struct sockaddr_in src;
    socklen_t slen = sizeof(src);
    int n;
#ifdef _WIN32
    n = recvfrom(s->fd, (char *)buf, (int)cap, 0, (struct sockaddr *)&src, &slen);
#else
    n = (int)recvfrom(s->fd, buf, cap, 0, (struct sockaddr *)&src, &slen);
#endif
    if (n < 0) {
        return -1;
    }
    if (addr && addr_cap) {
        inet_ntop(AF_INET, &src.sin_addr, addr, (socklen_t)addr_cap);
    }
    if (port) {
        *port = ntohs(src.sin_port);
    }
    return n;
}

bool nw_lan_local_ip(char *out, size_t cap)
{
    if (!out || cap == 0) {
        return false;
    }
    out[0] = '\0';
    NwLanFd fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd == NW_LAN_INVALID) {
        return false;
    }
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(9); /* discard: never sent, only routes the socket */
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    bool ok = false;
    if (connect(fd, (struct sockaddr *)&dst, sizeof(dst)) == 0) {
        struct sockaddr_in local;
        socklen_t llen = sizeof(local);
        if (getsockname(fd, (struct sockaddr *)&local, &llen) == 0 &&
            inet_ntop(AF_INET, &local.sin_addr, out, (socklen_t)cap) != NULL) {
            ok = true;
        }
    }
#ifdef _WIN32
    closesocket(fd);
#else
    close(fd);
#endif
    return ok;
}

bool nw_lan_parse_addr(const char *text, char *out, size_t cap)
{
    if (!text || !out || cap < 16) {
        return false;
    }
    struct in_addr addr;
    if (inet_pton(AF_INET, text, &addr) != 1) {
        return false;
    }
    return inet_ntop(AF_INET, &addr, out, (socklen_t)cap) != NULL;
}
