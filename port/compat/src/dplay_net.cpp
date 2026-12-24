// The datagram transports of dplay_net.hpp: UDP over IPv4 (POSIX sockets; on the PSP the Wi-Fi brought up from its
// network settings) and the PSP's ad hoc PDP.
#include "dplay_net.hpp"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__3DS__) || defined(_WIN32)
#define PORTNET_NONE
#endif

#ifndef PORTNET_NONE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#if !defined(__PSP__)
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <time.h>
#endif
#endif

#if defined(__PSP__)
#include <pspkernel.h>
#include <psprtc.h>
#include <pspnet.h>
#include <pspnet_adhoc.h>
#include <pspnet_adhocctl.h>
#include <pspnet_apctl.h>
#include <pspnet_inet.h>
#include <psputility.h>
#include <psputility_netmodules.h>
#include <psputility_netparam.h>
#endif

namespace PortNet
{
namespace
{
const uint16_t kPort = 47624; // DirectPlay's

uint16_t PortFromEnv()
{
    const char* p = getenv("GTA2_NET_PORT");
    return p && *p ? (uint16_t)atoi(p) : kPort;
}
} // namespace

uint32_t NowMs()
{
#if defined(__PSP__)
    u64 tick;
    sceRtcGetCurrentTick(&tick);
    return (uint32_t)(tick / (sceRtcGetTickResolution() / 1000));
#elif defined(PORTNET_NONE)
    return 0;
#else
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000);
#endif
}

namespace
{
// No network: what is sent goes nowhere (to the bots, which answer in the game itself).
class LocalTransport : public Transport
{
  public:
    bool SendTo(const Addr&, const void*, int) override { return true; }
    bool SendDiscovery(const void*, int) override { return true; }
    int Receive(Addr*, void*, int) override { return 0; }
    void Describe(const Addr&, char* pOut, int size) override { snprintf(pOut, size, "local"); }
};
} // namespace

#ifdef PORTNET_NONE
bool HasProvider(Provider provider)
{
    return provider == kProviderLocal;
}
Transport* Open(Provider provider, const char*, const char** ppError)
{
    if (provider == kProviderLocal)
    {
        return new LocalTransport;
    }
    *ppError = "no network in this build";
    return 0;
}
#else

namespace
{
#if defined(__PSP__)
// ---- the PSP's network: its modules and libraries, once ----
bool sCommonUp, sInetUp, sAdhocUp;

bool CommonUp(const char** ppError)
{
    if (sCommonUp)
    {
        return true;
    }
    if (sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON) < 0)
    {
        *ppError = "could not load the network module";
        return false;
    }
    if (sceNetInit(128 * 1024, 42, 4 * 1024, 42, 4 * 1024) < 0)
    {
        *ppError = "sceNetInit failed";
        return false;
    }
    sCommonUp = true;
    return true;
}

bool WifiUp(const char** ppError)
{
    if (sInetUp)
    {
        int state = 0;
        if (sceNetApctlGetState(&state) >= 0 && state == PSP_NET_APCTL_STATE_GOT_IP)
        {
            return true;
        }
    }
    if (!CommonUp(ppError))
    {
        return false;
    }
    if (!sInetUp)
    {
        if (sceUtilityLoadNetModule(PSP_NET_MODULE_INET) < 0 || sceNetInetInit() < 0 || sceNetApctlInit(0x8000, 48) < 0)
        {
            *ppError = "could not start the PSP's Wi-Fi";
            return false;
        }
        sInetUp = true;
    }
    // The connection in the PSP's network settings: GTA2_PSP_WIFI_PROFILE, or the first there is.
    int profile = 0;
    if (const char* p = getenv("GTA2_PSP_WIFI_PROFILE"))
    {
        profile = atoi(p);
    }
    for (int i = 1; !profile && i <= 10; i++)
    {
        if (sceUtilityCheckNetParam(i) == 0)
        {
            profile = i;
        }
    }
    if (!profile)
    {
        *ppError = "no connection is set up in Settings > Network Settings";
        return false;
    }
    fprintf(stderr, "net: connecting with Wi-Fi connection %d\n", profile);
    if (sceNetApctlConnect(profile) < 0)
    {
        *ppError = "could not connect to the access point";
        return false;
    }
    int last = -1;
    for (int tries = 0; tries < 30 * 20; tries++) // 30 seconds
    {
        int state = 0;
        if (sceNetApctlGetState(&state) < 0)
        {
            break;
        }
        if (state != last)
        {
            fprintf(stderr, "net: Wi-Fi state %d\n", state);
            last = state;
        }
        if (state == PSP_NET_APCTL_STATE_GOT_IP)
        {
            return true;
        }
        if (tries > 20 && state == PSP_NET_APCTL_STATE_DISCONNECTED)
        {
            break;
        }
        sceKernelDelayThread(50 * 1000);
    }
    sceNetApctlDisconnect();
    *ppError = "the access point did not connect (is the WLAN switch on?)";
    return false;
}
#endif

// ---- UDP ----
class UdpTransport : public Transport
{
  public:
    ~UdpTransport()
    {
        if (mSocket >= 0)
        {
            close(mSocket);
        }
    }

    bool Start(const char* pHost, const char** ppError)
    {
        mSocket = socket(AF_INET, SOCK_DGRAM, 0);
        if (mSocket < 0)
        {
            *ppError = "no UDP socket";
            return false;
        }
        int one = 1;
        setsockopt(mSocket, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
#if defined(__PSP__)
        setsockopt(mSocket, SOL_SOCKET, SO_NONBLOCK, &one, sizeof(one));
#else
        fcntl(mSocket, F_SETFL, fcntl(mSocket, F_GETFL) | O_NONBLOCK);
#endif
        // The game's port if free (where the hosts listen), else any: a second copy on one PC can still join.
        const uint16_t port = PortFromEnv();
        sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
        sa.sin_port = htons(port);
        if (bind(mSocket, (sockaddr*)&sa, sizeof(sa)) < 0)
        {
            sa.sin_port = 0;
            if (bind(mSocket, (sockaddr*)&sa, sizeof(sa)) < 0)
            {
                *ppError = "could not bind a UDP port";
                return false;
            }
            fprintf(stderr, "net: port %u is taken, so this one can join but not be found as a host\n", port);
        }
        // Where discovery goes: the host given (GTA2_NET_HOST, or the game's), else the broadcast addresses.
        const char* pEnvHost = getenv("GTA2_NET_HOST");
        const char* host = pEnvHost && *pEnvHost ? pEnvHost : pHost;
        if (host && *host)
        {
            in_addr a;
            if (!Resolve(host, &a))
            {
                *ppError = "the host address is not valid";
                return false;
            }
            AddDiscovery(a.s_addr, port);
        }
        else
        {
            AddBroadcasts(port);
        }
        return true;
    }

    bool SendTo(const Addr& to, const void* pData, int len) override
    {
        // GTA2_NET_DROP: the percentage of datagrams to lose, to test the resends.
        static const int sDrop = getenv("GTA2_NET_DROP") ? atoi(getenv("GTA2_NET_DROP")) : 0;
        if (sDrop > 0 && rand() % 100 < sDrop)
        {
            return true;
        }
        sockaddr_in sa = ToSockaddr(to);
        return sendto(mSocket, (const char*)pData, len, 0, (sockaddr*)&sa, sizeof(sa)) == len;
    }

    bool SendDiscovery(const void* pData, int len) override
    {
        bool any = false;
        for (int i = 0; i < mNumDiscovery; i++)
        {
            any |= SendTo(mDiscovery[i], pData, len);
        }
        return any;
    }

    int Receive(Addr* pFrom, void* pData, int maxLen) override
    {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(mSocket, &fds);
        timeval tv = {0, 0};
        if (select(mSocket + 1, &fds, 0, 0, &tv) <= 0)
        {
            return 0;
        }
        sockaddr_in sa;
        socklen_t sl = sizeof(sa);
        const int n = (int)recvfrom(mSocket, (char*)pData, maxLen, 0, (sockaddr*)&sa, &sl);
        if (n <= 0)
        {
            return 0;
        }
        *pFrom = FromSockaddr(sa);
        return n;
    }

    void Describe(const Addr& addr, char* pOut, int size) override
    {
        snprintf(pOut, size, "%u.%u.%u.%u:%u", addr.mBytes[0], addr.mBytes[1], addr.mBytes[2], addr.mBytes[3],
                 (addr.mBytes[4] << 8) | addr.mBytes[5]);
    }

  private:
    int mSocket = -1;
    Addr mDiscovery[8];
    int mNumDiscovery = 0;

    static Addr FromSockaddr(const sockaddr_in& sa)
    {
        Addr a;
        memset(&a, 0, sizeof(a));
        memcpy(a.mBytes, &sa.sin_addr.s_addr, 4); // network order: a.b.c.d
        memcpy(a.mBytes + 4, &sa.sin_port, 2);
        return a;
    }

    static sockaddr_in ToSockaddr(const Addr& a)
    {
        sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        memcpy(&sa.sin_addr.s_addr, a.mBytes, 4);
        memcpy(&sa.sin_port, a.mBytes + 4, 2);
        return sa;
    }

    void AddDiscovery(uint32_t addrNetOrder, uint16_t port)
    {
        if (mNumDiscovery >= 8)
        {
            return;
        }
        sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_addr.s_addr = addrNetOrder;
        sa.sin_port = htons(port);
        const Addr a = FromSockaddr(sa);
        for (int i = 0; i < mNumDiscovery; i++)
        {
            if (mDiscovery[i] == a)
            {
                return;
            }
        }
        mDiscovery[mNumDiscovery++] = a;
    }

    void AddBroadcasts(uint16_t port)
    {
        AddDiscovery(htonl(INADDR_BROADCAST), port);
#if defined(__PSP__)
        // The subnet's own broadcast too (some routers drop 255.255.255.255).
        union SceNetApctlInfo ip, mask;
        if (sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &ip) >= 0 && sceNetApctlGetInfo(PSP_NET_APCTL_INFO_SUBNETMASK, &mask) >= 0)
        {
            in_addr a, m;
            if (inet_aton(ip.ip, &a) && inet_aton(mask.subNetMask, &m))
            {
                AddDiscovery(a.s_addr | ~m.s_addr, port);
            }
            fprintf(stderr, "net: this PSP is %s\n", ip.ip);
        }
#else
        ifaddrs* list = 0;
        if (getifaddrs(&list) == 0)
        {
            for (ifaddrs* i = list; i; i = i->ifa_next)
            {
                if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
                {
                    continue;
                }
                if (i->ifa_flags & IFF_LOOPBACK)
                {
                    AddDiscovery(((sockaddr_in*)i->ifa_addr)->sin_addr.s_addr, port); // copies on this PC
                }
                else if ((i->ifa_flags & IFF_BROADCAST) && i->ifa_broadaddr)
                {
                    AddDiscovery(((sockaddr_in*)i->ifa_broadaddr)->sin_addr.s_addr, port);
                }
            }
            freeifaddrs(list);
        }
#endif
    }

    static bool Resolve(const char* host, in_addr* pOut)
    {
        if (inet_aton(host, pOut))
        {
            return true;
        }
#if !defined(__PSP__)
        addrinfo hints, *res = 0;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host, 0, &hints, &res) == 0 && res)
        {
            *pOut = ((sockaddr_in*)res->ai_addr)->sin_addr;
            freeaddrinfo(res);
            return true;
        }
#endif
        return false;
    }
};

#if defined(__PSP__)
// ---- ad hoc: PDP datagrams in an ad hoc group named for the game ----
class AdhocTransport : public Transport
{
  public:
    ~AdhocTransport()
    {
        if (mPdp >= 0)
        {
            sceNetAdhocPdpDelete(mPdp, 0);
        }
    }

    bool Start(const char** ppError)
    {
        if (!AdhocUp(ppError))
        {
            return false;
        }
        mPort = PortFromEnv();
        mPdp = sceNetAdhocPdpCreate(mMac, mPort, 0x4000, 0);
        if (mPdp < 0)
        {
            *ppError = "could not open an ad hoc port";
            return false;
        }
        return true;
    }

    bool SendTo(const Addr& to, const void* pData, int len) override
    {
        unsigned char mac[6];
        memcpy(mac, to.mBytes, 6);
        const unsigned short port = (unsigned short)((to.mBytes[6] << 8) | to.mBytes[7]);
        return sceNetAdhocPdpSend(mPdp, mac, port, const_cast<void*>(pData), len, 0, 1) >= 0;
    }

    bool SendDiscovery(const void* pData, int len) override
    {
        Addr a;
        memset(a.mBytes, 0xFF, 6);
        a.mBytes[6] = mPort >> 8;
        a.mBytes[7] = mPort & 0xFF;
        return SendTo(a, pData, len);
    }

    int Receive(Addr* pFrom, void* pData, int maxLen) override
    {
        unsigned char mac[6];
        unsigned short port = 0;
        int len = maxLen;
        if (sceNetAdhocPdpRecv(mPdp, mac, &port, pData, &len, 0, 1) < 0 || len <= 0)
        {
            return 0;
        }
        memcpy(pFrom->mBytes, mac, 6);
        pFrom->mBytes[6] = port >> 8;
        pFrom->mBytes[7] = port & 0xFF;
        return len;
    }

    void Describe(const Addr& a, char* pOut, int size) override
    {
        snprintf(pOut, size, "%02x:%02x:%02x:%02x:%02x:%02x/%u", a.mBytes[0], a.mBytes[1], a.mBytes[2], a.mBytes[3], a.mBytes[4],
                 a.mBytes[5], (a.mBytes[6] << 8) | a.mBytes[7]);
    }

  private:
    int mPdp = -1;
    unsigned short mPort = 0;
    unsigned char mMac[6] = {};

    bool AdhocUp(const char** ppError)
    {
        if (!CommonUp(ppError))
        {
            return false;
        }
        if (!sAdhocUp)
        {
            struct productStruct product;
            memset(&product, 0, sizeof(product));
            memcpy(product.product, "REG2GTA02", 9);
            if (sceUtilityLoadNetModule(PSP_NET_MODULE_ADHOC) < 0 || sceNetAdhocInit() < 0 ||
                sceNetAdhocctlInit(0x2000, 0x20, &product) < 0)
            {
                *ppError = "could not start ad hoc mode";
                return false;
            }
            sAdhocUp = true;
            if (sceNetAdhocctlConnect("GTA2") < 0)
            {
                *ppError = "could not join the ad hoc group";
                return false;
            }
            int state = 0;
            for (int tries = 0; tries < 20 * 20 && state != 1; tries++) // 20 seconds; 1: connected
            {
                if (sceNetAdhocctlGetState(&state) < 0)
                {
                    break;
                }
                sceKernelDelayThread(50 * 1000);
            }
            if (state != 1)
            {
                *ppError = "the ad hoc group did not start (is the WLAN switch on?)";
                return false;
            }
        }
        sceNetGetLocalEtherAddr(mMac);
        fprintf(stderr, "net: ad hoc as %02x:%02x:%02x:%02x:%02x:%02x\n", mMac[0], mMac[1], mMac[2], mMac[3], mMac[4], mMac[5]);
        return true;
    }
};
#endif
} // namespace

bool HasProvider(Provider provider)
{
#if defined(__PSP__)
    return true;
#else
    return provider != kProviderAdhoc;
#endif
}

Transport* Open(Provider provider, const char* pHost, const char** ppError)
{
    if (provider == kProviderLocal)
    {
        return new LocalTransport;
    }
#if defined(__PSP__)
    if (provider == kProviderAdhoc)
    {
        AdhocTransport* t = new AdhocTransport;
        if (!t->Start(ppError))
        {
            delete t;
            return 0;
        }
        return t;
    }
    if (!WifiUp(ppError))
    {
        return 0;
    }
#else
    if (provider != kProviderUdp)
    {
        *ppError = "ad hoc is the PSP's";
        return 0;
    }
#endif
    UdpTransport* t = new UdpTransport;
    if (!t->Start(pHost, ppError))
    {
        delete t;
        return 0;
    }
    return t;
}
#endif
} // namespace PortNet
