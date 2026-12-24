// The datagram transports under the port's DirectPlay (dplay_port.cpp): UDP over IPv4 (Wi-Fi on the PSP, the network
// on a PC) and, on the PSP, ad hoc PDP. DirectPlay's reliability, sessions and players are built on them there.
#pragma once

#include <stdint.h>
#include <string.h>

namespace PortNet
{
// An endpoint: IPv4 address and port, or an ad hoc MAC address and port.
struct Addr
{
    uint8_t mBytes[8];
    bool operator==(const Addr& o) const { return memcmp(mBytes, o.mBytes, sizeof(mBytes)) == 0; }
    bool operator!=(const Addr& o) const { return !(*this == o); }
    bool operator<(const Addr& o) const { return memcmp(mBytes, o.mBytes, sizeof(mBytes)) < 0; }
};

// The largest datagram the port sends (under the PSP's ad hoc and Ethernet limits).
const int kMaxDatagram = 1400;

class Transport
{
  public:
    virtual ~Transport() {}
    // Sends one datagram; false if it could not go (the network down).
    virtual bool SendTo(const Addr& to, const void* pData, int len) = 0;
    // To every machine that may host: the local network's broadcast address, or the host typed in for TCP/IP.
    virtual bool SendDiscovery(const void* pData, int len) = 0;
    // One received datagram, without waiting: its length, 0 for none.
    virtual int Receive(Addr* pFrom, void* pData, int maxLen) = 0;
    // For the log: "192.168.1.20:47624" or "00:11:22:33:44:55/47624".
    virtual void Describe(const Addr& addr, char* pOut, int size) = 0;
};

// The service providers, as DirectPlay's EnumConnections lists them.
enum Provider
{
    kProviderUdp,   // DPSPGUID_TCPIP: "Wi-Fi" on the PSP, the network on a PC
    kProviderAdhoc, // the PSP's ad hoc mode
    kProviderLocal, // no network: a game with bots alone
};

// Whether this build offers the provider (ad hoc on the PSP only).
bool HasProvider(Provider provider);
// Opens it: the network brought up if needed (the PSP's Wi-Fi profile or ad hoc group), then a socket. pHost: the
// address DirectPlay's TCP/IP connection carries (DPAID_INet), empty or null for the local network's broadcast.
// Null with *ppError set when it cannot.
Transport* Open(Provider provider, const char* pHost, const char** ppError);
// Milliseconds, monotonic.
uint32_t NowMs();
} // namespace PortNet
