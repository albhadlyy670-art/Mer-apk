/* Minimal UDP sockets for Wi-Fi LAN play: BSD sockets on Android/Linux/macOS, Winsock on Windows. */
#ifndef NUWORLD_PLATFORM_LAN_H
#define NUWORLD_PLATFORM_LAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#include <winsock2.h>
typedef SOCKET NwLanFd;
#define NW_LAN_INVALID INVALID_SOCKET
#else
typedef int NwLanFd;
#define NW_LAN_INVALID (-1)
#endif

typedef struct NwLanSocket {
    NwLanFd fd;
    uint16_t port;
} NwLanSocket;

void nw_lan_startup(void);
void nw_lan_cleanup(void);

/* Bind 0.0.0.0:port, non-blocking, broadcast enabled. */
bool nw_lan_open(NwLanSocket *s, uint16_t port);
void nw_lan_close(NwLanSocket *s);
/* addr NULL or "": broadcast (255.255.255.255). */
bool nw_lan_send(NwLanSocket *s, const char *addr, uint16_t port, const void *data, size_t len);
/* Bytes read, or -1 when nothing is waiting. addr/port filled when non-NULL. */
int nw_lan_recv(NwLanSocket *s, void *buf, size_t cap, char *addr, size_t addr_cap, uint16_t *port);
/* This device's Wi-Fi address, via a connected UDP socket's local name. */
bool nw_lan_local_ip(char *out, size_t cap);
/* Dotted-quad validation; copies into out. */
bool nw_lan_parse_addr(const char *text, char *out, size_t cap);

#endif
