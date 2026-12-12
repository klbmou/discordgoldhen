#ifndef _SCE_NET_H_
#define _SCE_NET_H_

#include <stddef.h>
#include <stdint.h>

#include <orbis/_types/net.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ORBIS_NET_SOL_SOCKET 0xffff
#define ORBIS_NET_SO_REUSEADDR 0x4
#define ORBIS_NET_ERROR_EBUSY 0x80410110
#define ORBIS_NET_SO_SNDTIMEO 0x1005
#define ORBIS_NET_SO_RCVTIMEO 0x1006
#define ORBIS_NET_SO_NBIO 0x2000
#define ORBIS_NET_IPPROTO_UDP 17

#ifndef SO_SNDTIMEO
#define SO_SNDTIMEO ORBIS_NET_SO_SNDTIMEO
#endif
#ifndef SO_RCVTIMEO
#define SO_RCVTIMEO ORBIS_NET_SO_RCVTIMEO
#endif
#ifndef SO_NBIO
#define SO_NBIO ORBIS_NET_SO_NBIO
#endif
#ifndef SOL_SOCKET
#define SOL_SOCKET ORBIS_NET_SOL_SOCKET
#endif

typedef struct OrbisNetInAddr {
    OrbisNetInAddr_t s_addr;
} OrbisNetInAddr;

int sceNetInit(void);
int sceNetPoolCreate(const char *name, int size, int flags);
OrbisNetId sceNetSocket(const char *name, int domain, int type, int protocol);
int sceNetBind(OrbisNetId s, const OrbisNetSockaddr *name, OrbisNetSocklen_t namelen);
int sceNetListen(OrbisNetId s, int backlog);
OrbisNetId sceNetAccept(OrbisNetId s, OrbisNetSockaddr *addr, OrbisNetSocklen_t *addrlen);
int sceNetConnect(OrbisNetId s, const OrbisNetSockaddr *name, OrbisNetSocklen_t namelen);
int sceNetSetsockopt(OrbisNetId s, int level, int optname, const void *optval, OrbisNetSocklen_t optlen);
int sceNetSend(OrbisNetId s, const void *msg, size_t len, int flags);
int sceNetRecv(OrbisNetId s, void *buf, size_t len, int flags);
int sceNetSendto(OrbisNetId s, const void *msg, size_t len, int flags,
                 const OrbisNetSockaddr *to, OrbisNetSocklen_t tolen);
int sceNetRecvfrom(OrbisNetId s, void *buf, size_t len, int flags,
                   OrbisNetSockaddr *from, OrbisNetSocklen_t *fromlen);
int sceNetSocketClose(OrbisNetId s);
int sceNetResolverCreate(const char *name, OrbisNetId memid, unsigned int flags);
int sceNetResolverStartNtoa(int rid, const char *host, OrbisNetInAddr *addr,
                            unsigned int timeout_us, int retry, unsigned int flags);
int sceNetResolverDestroy(int rid);
int sceNetInetPton(int af, const char *src, void *dst);
uint16_t sceNetHtons(uint16_t hostshort);
uint32_t sceNetHtonl(uint32_t hostlong);
uint16_t sceNetNtohs(uint16_t netshort);
uint32_t sceNetNtohl(uint32_t netlong);

#ifdef __cplusplus
}
#endif

#endif
