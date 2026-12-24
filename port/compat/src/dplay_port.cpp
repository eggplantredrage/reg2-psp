// DirectPlay 3 for the port: the subset GTA2's NetPlay uses (sessions, players, groups and their data, messages,
// system messages, chat, the lobby's addresses), on the datagram transports of dplay_net.hpp.
//
// - The host holds the session: it gives players and groups their ids and every change goes through it, then out to
//   every machine as an event, so each keeps the same copy (what EnumGroups, GetGroupData and the rest read).
// - Messages between players go through the host (a star): fine on a local network and ad hoc, and no machine needs
//   another's address.
// - Every message but the discovery is delivered once and in order: each peer link numbers its datagrams, acks them
//   and sends again what was not acked (GTA2's lockstep stalls on a lost input otherwise).
// - Everything runs on the game's thread: the network is read on each call (Receive, Send, EnumSessions, ...).
//
// Wire format: little-endian, written byte by byte (MIPS takes no unaligned word), strings as UTF-16 units, the same
// on a PC and a PSP so that they can play together.
#include <dplay.h>
#include <dplobby.h>
#include "dplay_net.hpp"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <set>
#include <string>
#include <vector>

// The ad hoc provider's GUID (none is DirectX's): {8F2C1A40-6B1E-4C59-9A3D-52B4E8D6C2A1}.
// DirectPlay's DPAID_TotalSize: the first element of every compound address, its whole size.
static const GUID kTotalSizeGuid = {0x1318F560, 0x912C, 0x11D0, {0x9D, 0xAA, 0x00, 0xA0, 0xC9, 0x0A, 0x43, 0xCB}};
// The port's own provider for games with bots alone: {8F2C1A41-6B1E-4C59-9A3D-52B4E8D6C2A1}.
static const GUID kLocalSpGuid = {0x8F2C1A41, 0x6B1E, 0x4C59, {0x9A, 0x3D, 0x52, 0xB4, 0xE8, 0xD6, 0xC2, 0xA1}};
static const GUID kAdhocSpGuid = {0x8F2C1A40, 0x6B1E, 0x4C59, {0x9A, 0x3D, 0x52, 0xB4, 0xE8, 0xD6, 0xC2, 0xA1}};

#ifndef DPERR_NOMESSAGES
#define DPERR_NOMESSAGES MAKE_DPHRESULT(190)
#endif
#ifndef DPERR_GENERIC
#define DPERR_GENERIC E_FAIL
#endif
#ifndef DPERR_INVALIDPARAMS
#define DPERR_INVALIDPARAMS ((HRESULT)0x80070057L)
#endif
#ifndef DPERR_INVALIDPLAYER
#define DPERR_INVALIDPLAYER MAKE_DPHRESULT(150)
#endif
#ifndef DPERR_INVALIDGROUP
#define DPERR_INVALIDGROUP MAKE_DPHRESULT(155)
#endif
#ifndef DPERR_NOSESSIONS
#define DPERR_NOSESSIONS MAKE_DPHRESULT(220)
#endif
#ifndef DPERR_NOCONNECTION
#define DPERR_NOCONNECTION MAKE_DPHRESULT(180)
#endif
#ifndef DPERR_UNSUPPORTED
#define DPERR_UNSUPPORTED E_NOTIMPL
#endif
#ifndef DPERR_TIMEOUT
#define DPERR_TIMEOUT MAKE_DPHRESULT(270)
#endif
#ifndef DPERR_CANTCREATEPLAYER
#define DPERR_CANTCREATEPLAYER MAKE_DPHRESULT(70)
#endif
#ifndef DPESC_TIMEDOUT
#define DPESC_TIMEDOUT 0x00000001
#endif

namespace
{
using PortNet::Addr;
using PortNet::NowMs;

const uint8_t kMagic0 = 'G', kMagic1 = '2';
const uint8_t kVersion = 1;
const uint16_t kDefaultPort = 47624; // DirectPlay's

// Datagram kinds.
enum : uint8_t
{
    kDgDiscover = 1,  // unreliable: who hosts a GTA2 session?
    kDgSession = 2,   // unreliable: a host's answer
    kDgReliable = 3,  // seq u32, then a message
    kDgAck = 4,       // seq u32
    kDgKeepAlive = 5, // nothing, keeps the link from timing out
};

// Messages carried reliably.
enum : uint8_t
{
    kMsgJoin = 1,          // client -> host: session guid
    kMsgJoined = 2,        // host -> client: result, machine id, the session's state
    kMsgCreatePlayer = 3,  // client -> host: request id, name, data
    kMsgPlayerId = 4,      // host -> client: request id, player id
    kMsgOp = 5,            // client -> host: an operation for the host to apply
    kMsgEvent = 6,         // host -> clients: a change to apply (and maybe to report as a system message)
    kMsgApp = 7,           // either way: from, to, data
    kMsgChat = 8,          // either way: from, to, text
    kMsgLeave = 9,         // client -> host: leaving
    kMsgCreateGroup = 10,  // client -> host: request id, name, data
    kMsgGroupId = 11,      // host -> client: request id, group id
};

// Operations and events.
enum : uint8_t
{
    kOpAddToGroup = 1,
    kOpDeleteFromGroup = 2,
    kOpDestroyPlayer = 3,
    kOpDestroyGroup = 4,
    kOpSetPlayerData = 5,
    kOpSetGroupData = 6,
    kOpSessionDesc = 7,
    kEvCreatePlayer = 20,
    kEvCreateGroup = 21,
};

const uint32_t kResendMs = 200;
const uint32_t kKeepAliveMs = 1000;
const uint32_t kLinkTimeoutMs = 10000;
const uint32_t kBlockingTimeoutMs = 5000;
const uint32_t kSessionExpiryMs = 4000;

// ---- byte buffers ----

struct Writer
{
    std::vector<uint8_t> mBuf;
    void U8(uint8_t v) { mBuf.push_back(v); }
    void U16(uint16_t v)
    {
        U8(v & 0xFF);
        U8(v >> 8);
    }
    void U32(uint32_t v)
    {
        U16(v & 0xFFFF);
        U16(v >> 16);
    }
    void Bytes(const void* p, size_t n)
    {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        mBuf.insert(mBuf.end(), b, b + n);
    }
    void Blob(const std::vector<uint8_t>& v)
    {
        U32((uint32_t)v.size());
        Bytes(v.data(), v.size());
    }
    void Str(const std::u16string& s)
    {
        U16((uint16_t)s.size());
        for (char16_t c : s)
        {
            U16((uint16_t)c);
        }
    }
    void Guid(const GUID& g)
    {
        U32(g.Data1);
        U16(g.Data2);
        U16(g.Data3);
        Bytes(g.Data4, 8);
    }
};

struct Reader
{
    const uint8_t* mP;
    size_t mLeft;
    bool mOk = true;
    Reader(const void* p, size_t n) : mP(static_cast<const uint8_t*>(p)), mLeft(n) {}
    bool Need(size_t n)
    {
        if (mLeft < n)
        {
            mOk = false;
            return false;
        }
        return true;
    }
    uint8_t U8()
    {
        if (!Need(1))
        {
            return 0;
        }
        mLeft--;
        return *mP++;
    }
    uint16_t U16()
    {
        const uint16_t lo = U8();
        return lo | (uint16_t)(U8() << 8);
    }
    uint32_t U32()
    {
        const uint32_t lo = U16();
        return lo | ((uint32_t)U16() << 16);
    }
    void Bytes(void* p, size_t n)
    {
        if (!Need(n))
        {
            return;
        }
        memcpy(p, mP, n);
        mP += n;
        mLeft -= n;
    }
    std::vector<uint8_t> Blob()
    {
        const uint32_t n = U32();
        std::vector<uint8_t> v;
        if (n <= mLeft)
        {
            v.assign(mP, mP + n);
            mP += n;
            mLeft -= n;
        }
        else
        {
            mOk = false;
        }
        return v;
    }
    std::u16string Str()
    {
        const uint16_t n = U16();
        std::u16string s;
        for (uint16_t i = 0; i < n && mOk; i++)
        {
            s.push_back((char16_t)U16());
        }
        return s;
    }
    GUID Guid()
    {
        GUID g;
        g.Data1 = U32();
        g.Data2 = U16();
        g.Data3 = U16();
        Bytes(g.Data4, 8);
        return g;
    }
};

// The game's wchar_t is 2 bytes in every port build (-fshort-wchar, and Windows).
std::u16string FromWide(const wchar_t* p)
{
    std::u16string s;
    while (p && *p)
    {
        s.push_back((char16_t)*p++);
    }
    return s;
}

std::u16string NameOf(LPDPNAME pName)
{
    return pName ? FromWide(pName->lpszShortName) : std::u16string();
}

std::vector<uint8_t> DataOf(LPVOID p, DWORD n)
{
    return p && n ? std::vector<uint8_t>(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + n) : std::vector<uint8_t>();
}

GUID NewGuid()
{
    static uint32_t sSeed;
    if (!sSeed)
    {
        sSeed = NowMs() * 2654435761u ^ (uint32_t)(size_t)&sSeed;
    }
    GUID g;
    uint8_t* b = reinterpret_cast<uint8_t*>(&g);
    for (size_t i = 0; i < sizeof(g); i++)
    {
        sSeed = sSeed * 1103515245u + 12345u;
        b[i] = (uint8_t)(sSeed >> 16);
    }
    return g;
}

// ---- the session's state, the same on every machine ----

struct Player
{
    std::u16string mName;
    std::vector<uint8_t> mData;
    uint32_t mMachine = 0;
};

struct Group
{
    std::u16string mName;
    std::vector<uint8_t> mData;
    std::set<DPID> mMembers;
};

// What the game reads with Receive: an application message or a system message, flattened as the game's buffer wants.
struct Incoming
{
    DPID mFrom = 0, mTo = 0;
    std::vector<uint8_t> mBytes; // ready to copy: a DPMSG_* with its pointers relative to the start (fixed at copy)
    std::vector<uint32_t> mPointers; // offsets of the pointer fields to fix up
};

// One peer link: numbered reliable datagrams, acked and sent again until acked, delivered in order.
struct Link
{
    Addr mAddr;
    uint32_t mMachine = 0;
    uint32_t mNextSend = 1;
    uint32_t mNextRecv = 1;
    struct Pending
    {
        std::vector<uint8_t> mDatagram;
        uint32_t mSentAt;
    };
    std::map<uint32_t, Pending> mUnacked;
    std::map<uint32_t, std::vector<uint8_t>> mEarly;
    uint32_t mLastHeard = 0;
    uint32_t mLastSent = 0;
};

class PortDirectPlay;
PortDirectPlay* sCurrent; // the one the lobby and the transports' callers refer to

class PortDirectPlay : public IDirectPlay3
{
  public:
    PortDirectPlay() {}
    ~PortDirectPlay()
    {
        CloseSession(true);
        delete mpTransport;
        if (sCurrent == this)
        {
            sCurrent = 0;
        }
    }

    // ---- IUnknown ----
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv)
    {
        if (riid == IID_IUnknown || riid == IID_IDirectPlay3 || riid == IID_IDirectPlay)
        {
            AddRef();
            *ppv = this;
            return S_OK;
        }
        *ppv = 0;
        return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)() { return ++mRefs; }
    STDMETHOD_(ULONG, Release)()
    {
        const ULONG n = --mRefs;
        if (!n)
        {
            delete this;
        }
        return n;
    }

    // ---- connections ----
    STDMETHOD(EnumConnections)(LPCGUID, LPDPENUMCONNECTIONSCALLBACK callback, LPVOID context, DWORD)
    {
        struct Entry
        {
            PortNet::Provider provider;
            const GUID* sp;
            const wchar_t* name;
        };
#if defined(__PSP__)
        static const Entry kEntries[] = {{PortNet::kProviderAdhoc, &kAdhocSpGuid, L"PSP Ad hoc"},
                                         {PortNet::kProviderUdp, &DPSPGUID_TCPIP, L"Wi-Fi (TCP/IP)"}};
#else
        static const Entry kEntries[] = {{PortNet::kProviderUdp, &DPSPGUID_TCPIP, L"Internet TCP/IP"},
                                         {PortNet::kProviderAdhoc, &kAdhocSpGuid, L"PSP Ad hoc"}};
#endif
        for (const Entry& e : kEntries)
        {
            if (!PortNet::HasProvider(e.provider))
            {
                continue;
            }
            // The connection is a compound address holding the service provider, as DirectPlay's.
            Writer w;
            w.Guid(kTotalSizeGuid);
            w.U32(4);
            w.U32(20 + 4 + 20 + 16);
            w.Guid(DPAID_ServiceProvider);
            w.U32(sizeof(GUID));
            w.Guid(*e.sp);
            DPNAME name;
            memset(&name, 0, sizeof(name));
            name.dwSize = sizeof(name);
            name.lpszShortName = const_cast<wchar_t*>(e.name);
            if (!callback(e.sp, w.mBuf.data(), (DWORD)w.mBuf.size(), &name, 0, context))
            {
                break;
            }
        }
        return DP_OK;
    }

    STDMETHOD(InitializeConnection)(LPVOID connection, DWORD)
    {
        if (!connection)
        {
            return DPERR_INVALIDPARAMS;
        }
        // The compound address: its size first, then the service provider and for TCP/IP maybe the host's address.
        GUID sp = DPSPGUID_TCPIP;
        std::string host;
        Reader first(connection, 24);
        const GUID firstType = first.Guid();
        first.U32();
        const uint32_t total = firstType == kTotalSizeGuid ? first.U32() : 0;
        if (!total || total > 4096)
        {
            return DPERR_INVALIDPARAMS;
        }
        Reader r(connection, total);
        while (r.mLeft >= 20)
        {
            const GUID type = r.Guid();
            const uint32_t size = r.U32();
            if (!r.Need(size))
            {
                break;
            }
            const uint8_t* data = r.mP;
            r.mP += size;
            r.mLeft -= size;
            if (type == DPAID_ServiceProvider && size == sizeof(GUID))
            {
                Reader g(data, size);
                sp = g.Guid();
            }
            else if (type == DPAID_INetW)
            {
                for (uint32_t k = 0; k + 1 < size; k += 2)
                {
                    const uint16_t c = data[k] | (data[k + 1] << 8);
                    if (!c)
                    {
                        break;
                    }
                    host.push_back(c < 128 ? (char)c : '?');
                }
            }
            else if (type == DPAID_INet)
            {
                for (uint32_t k = 0; k < size && data[k]; k++)
                {
                    host.push_back((char)data[k]);
                }
            }
        }
        const PortNet::Provider provider = sp == kAdhocSpGuid  ? PortNet::kProviderAdhoc
                                           : sp == kLocalSpGuid ? PortNet::kProviderLocal
                                                                : PortNet::kProviderUdp;
        delete mpTransport;
        const char* pError = "";
        mpTransport = PortNet::Open(provider, host.c_str(), &pError);
        if (!mpTransport)
        {
            fprintf(stderr, "dplay: %s: %s\n", provider == PortNet::kProviderAdhoc ? "ad hoc" : "UDP", pError);
            return DPERR_NOCONNECTION;
        }
        fprintf(stderr, "dplay: %s ready%s%s\n", provider == PortNet::kProviderAdhoc ? "ad hoc" : provider == PortNet::kProviderLocal ? "offline" : "UDP", host.empty() ? "" : ", host ",
                host.c_str());
        return DP_OK;
    }

    // ---- sessions ----
    STDMETHOD(EnumSessions)(LPDPSESSIONDESC2 desc, DWORD timeout, LPDPENUMSESSIONSCALLBACK2 callback, LPVOID context, DWORD flags)
    {
        if (!mpTransport || !desc)
        {
            return DPERR_NOCONNECTION;
        }
        mEnumApp = desc->guidApplication;
        SendDiscover();
        if (!(flags & DPENUMSESSIONS_ASYNC))
        {
            // Wait for answers for the timeout (a second if none given).
            const uint32_t until = NowMs() + (timeout ? timeout : 1000);
            while ((int32_t)(NowMs() - until) < 0)
            {
                Pump();
                SleepBriefly();
            }
        }
        Pump();
        const uint32_t now = NowMs();
        for (auto it = mFound.begin(); it != mFound.end();)
        {
            if (now - it->second.mSeen > kSessionExpiryMs)
            {
                it = mFound.erase(it);
            }
            else
            {
                ++it;
            }
        }
        for (auto& f : mFound)
        {
            Found& s = f.second;
            if ((flags & DPENUMSESSIONS_AVAILABLE) && ((s.mFlags & DPSESSION_JOINDISABLED) || s.mCurrent >= s.mMax))
            {
                continue;
            }
            std::vector<wchar_t> name(s.mName.begin(), s.mName.end());
            name.push_back(0);
            DPSESSIONDESC2 d;
            memset(&d, 0, sizeof(d));
            d.dwSize = sizeof(d);
            d.dwFlags = s.mFlags;
            d.guidInstance = s.mInstance;
            d.guidApplication = s.mApp;
            d.dwMaxPlayers = s.mMax;
            d.dwCurrentPlayers = s.mCurrent;
            d.lpszSessionName = name.data();
            DWORD t = 0;
            if (!callback(&d, &t, 0, context))
            {
                return DP_OK;
            }
        }
        DWORD t = 0;
        callback(NULL, &t, DPESC_TIMEDOUT, context);
        return DP_OK;
    }

    STDMETHOD(Open)(LPDPSESSIONDESC2 desc, DWORD flags)
    {
        if (!mpTransport || !desc)
        {
            return DPERR_NOCONNECTION;
        }
        CloseSession(false);
        sCurrent = this; // the one with the session, for the bots
        if (flags & DPOPEN_CREATE)
        {
            mIsHost = true;
            mOpen = true;
            mMachine = 1;
            mNextMachine = 2;
            mDesc.mInstance = NewGuid();
            mDesc.mApp = desc->guidApplication;
            mDesc.mFlags = desc->dwFlags;
            mDesc.mMax = desc->dwMaxPlayers ? desc->dwMaxPlayers : 6;
            mDesc.mName = FromWide(desc->lpszSessionName);
            desc->guidInstance = mDesc.mInstance;
            fprintf(stderr, "dplay: hosting \"%s\"\n", Narrow(mDesc.mName).c_str());
            return DP_OK;
        }
        // Join: the host is the one whose answer named this instance.
        auto it = mFound.find(desc->guidInstance);
        if (it == mFound.end())
        {
            return DPERR_NOSESSIONS;
        }
        mIsHost = false;
        mHostAddr = it->second.mHost;
        Link& host = LinkTo(mHostAddr);
        host.mMachine = 1;
        Writer w;
        w.U8(kMsgJoin);
        w.Guid(desc->guidInstance);
        SendReliable(host, w.mBuf);
        mJoinResult = -1;
        if (!WaitFor([this] { return mJoinResult >= 0; }))
        {
            fprintf(stderr, "dplay: no answer from the host\n");
            CloseSession(false);
            return DPERR_TIMEOUT;
        }
        if (mJoinResult != 1)
        {
            CloseSession(false);
            return DPERR_NOSESSIONS;
        }
        mOpen = true;
        mDesc.mInstance = desc->guidInstance;
        mDesc.mApp = desc->guidApplication;
        fprintf(stderr, "dplay: joined as machine %u\n", (unsigned)mMachine);
        return DP_OK;
    }

    STDMETHOD(Close)()
    {
        CloseSession(true);
        return DP_OK;
    }

    STDMETHOD(GetSessionDesc)(LPVOID pData, LPDWORD pSize)
    {
        const DWORD need = sizeof(DPSESSIONDESC2) + (DWORD)(mDesc.mName.size() + 1) * 2;
        if (!pSize)
        {
            return DPERR_INVALIDPARAMS;
        }
        if (!pData || *pSize < need)
        {
            *pSize = need;
            return DPERR_BUFFERTOOSMALL;
        }
        DPSESSIONDESC2* d = static_cast<DPSESSIONDESC2*>(pData);
        memset(d, 0, sizeof(*d));
        d->dwSize = sizeof(*d);
        d->dwFlags = mDesc.mFlags;
        d->guidInstance = mDesc.mInstance;
        d->guidApplication = mDesc.mApp;
        d->dwMaxPlayers = mDesc.mMax;
        d->dwCurrentPlayers = (DWORD)mPlayers.size();
        wchar_t* name = reinterpret_cast<wchar_t*>(d + 1);
        for (size_t i = 0; i < mDesc.mName.size(); i++)
        {
            name[i] = mDesc.mName[i];
        }
        name[mDesc.mName.size()] = 0;
        d->lpszSessionName = name;
        return DP_OK;
    }

    STDMETHOD(SetSessionDesc)(LPDPSESSIONDESC2 desc, DWORD)
    {
        if (!desc || !mOpen)
        {
            return DPERR_INVALIDPARAMS;
        }
        Writer w;
        w.U8(kOpSessionDesc);
        w.U32(desc->dwFlags);
        w.U32(desc->dwMaxPlayers);
        w.Str(desc->lpszSessionName ? FromWide(desc->lpszSessionName) : mDesc.mName);
        return Operate(w.mBuf);
    }

    // ---- players and groups ----
    STDMETHOD(CreatePlayer)(LPDPID pPlayer, LPDPNAME name, HANDLE, LPVOID pData, DWORD size, DWORD)
    {
        if (!mOpen || !pPlayer)
        {
            return DPERR_INVALIDPARAMS;
        }
        if (mIsHost)
        {
            *pPlayer = HostCreatePlayer(NameOf(name), DataOf(pData, size), mMachine);
            return DP_OK;
        }
        const uint32_t req = ++mNextRequest;
        Writer w;
        w.U8(kMsgCreatePlayer);
        w.U32(req);
        w.Str(NameOf(name));
        w.Blob(DataOf(pData, size));
        SendReliable(LinkTo(mHostAddr), w.mBuf);
        mReplyRequest = req;
        mReplyId = 0;
        if (!WaitFor([this] { return mReplyId != 0; }))
        {
            return DPERR_CANTCREATEPLAYER;
        }
        *pPlayer = mReplyId;
        mLocalPlayers.insert(mReplyId);
        return DP_OK;
    }

    STDMETHOD(CreateGroup)(LPDPID pGroup, LPDPNAME name, LPVOID pData, DWORD size, DWORD)
    {
        if (!mOpen || !pGroup)
        {
            return DPERR_INVALIDPARAMS;
        }
        if (mIsHost)
        {
            *pGroup = HostCreateGroup(NameOf(name), DataOf(pData, size), mMachine);
            return DP_OK;
        }
        const uint32_t req = ++mNextRequest;
        Writer w;
        w.U8(kMsgCreateGroup);
        w.U32(req);
        w.Str(NameOf(name));
        w.Blob(DataOf(pData, size));
        SendReliable(LinkTo(mHostAddr), w.mBuf);
        mReplyRequest = req;
        mReplyId = 0;
        if (!WaitFor([this] { return mReplyId != 0; }))
        {
            return DPERR_GENERIC;
        }
        *pGroup = mReplyId;
        return DP_OK;
    }

    STDMETHOD(AddPlayerToGroup)(DPID group, DPID player) { return Op2(kOpAddToGroup, group, player); }
    STDMETHOD(DeletePlayerFromGroup)(DPID group, DPID player) { return Op2(kOpDeleteFromGroup, group, player); }
    STDMETHOD(DestroyPlayer)(DPID player) { return Op2(kOpDestroyPlayer, player, 0); }
    STDMETHOD(DestroyGroup)(DPID group) { return Op2(kOpDestroyGroup, group, 0); }

    STDMETHOD(SetPlayerData)(DPID player, LPVOID pData, DWORD size, DWORD)
    {
        Writer w;
        w.U8(kOpSetPlayerData);
        w.U32(player);
        w.Blob(DataOf(pData, size));
        return Operate(w.mBuf);
    }

    STDMETHOD(SetGroupData)(DPID group, LPVOID pData, DWORD size, DWORD)
    {
        Writer w;
        w.U8(kOpSetGroupData);
        w.U32(group);
        w.Blob(DataOf(pData, size));
        return Operate(w.mBuf);
    }

    STDMETHOD(GetPlayerData)(DPID player, LPVOID pData, LPDWORD pSize, DWORD)
    {
        Pump();
        auto it = mPlayers.find(player);
        if (it == mPlayers.end())
        {
            return DPERR_INVALIDPLAYER;
        }
        return CopyOut(it->second.mData, pData, pSize);
    }

    STDMETHOD(GetGroupData)(DPID group, LPVOID pData, LPDWORD pSize, DWORD)
    {
        Pump();
        auto it = mGroups.find(group);
        if (it == mGroups.end())
        {
            return DPERR_INVALIDGROUP;
        }
        return CopyOut(it->second.mData, pData, pSize);
    }

    STDMETHOD(EnumGroups)(LPGUID, LPDPENUMPLAYERSCALLBACK2 callback, LPVOID context, DWORD)
    {
        Pump();
        for (auto& g : mGroups)
        {
            if (!CallBack(callback, g.first, DPPLAYERTYPE_GROUP, g.second.mName, context))
            {
                break;
            }
        }
        return DP_OK;
    }

    STDMETHOD(EnumPlayers)(LPGUID, LPDPENUMPLAYERSCALLBACK2 callback, LPVOID context, DWORD)
    {
        Pump();
        for (auto& p : mPlayers)
        {
            if (!CallBack(callback, p.first, DPPLAYERTYPE_PLAYER, p.second.mName, context))
            {
                break;
            }
        }
        return DP_OK;
    }

    STDMETHOD(EnumGroupPlayers)(DPID group, LPGUID, LPDPENUMPLAYERSCALLBACK2 callback, LPVOID context, DWORD)
    {
        Pump();
        auto it = mGroups.find(group);
        if (it == mGroups.end())
        {
            return DPERR_INVALIDGROUP;
        }
        const std::set<DPID> members = it->second.mMembers;
        for (DPID id : members)
        {
            auto p = mPlayers.find(id);
            if (p != mPlayers.end() && !CallBack(callback, id, DPPLAYERTYPE_PLAYER, p->second.mName, context))
            {
                break;
            }
        }
        return DP_OK;
    }

    STDMETHOD(GetPlayerName)(DPID player, LPVOID pData, LPDWORD pSize)
    {
        auto it = mPlayers.find(player);
        if (it == mPlayers.end() || !pSize)
        {
            return DPERR_INVALIDPLAYER;
        }
        const DWORD need = sizeof(DPNAME) + (DWORD)(it->second.mName.size() + 1) * 2;
        if (!pData || *pSize < need)
        {
            *pSize = need;
            return DPERR_BUFFERTOOSMALL;
        }
        DPNAME* n = static_cast<DPNAME*>(pData);
        memset(n, 0, sizeof(*n));
        n->dwSize = sizeof(*n);
        wchar_t* s = reinterpret_cast<wchar_t*>(n + 1);
        for (size_t i = 0; i < it->second.mName.size(); i++)
        {
            s[i] = it->second.mName[i];
        }
        s[it->second.mName.size()] = 0;
        n->lpszShortName = s;
        return DP_OK;
    }

    // ---- messages ----
    STDMETHOD(Send)(DPID from, DPID to, DWORD, LPVOID pData, DWORD size)
    {
        if (!mOpen)
        {
            return DPERR_NOCONNECTION;
        }
        Writer w;
        w.U8(kMsgApp);
        w.U32(from);
        w.U32(to);
        w.Blob(DataOf(pData, size));
        if (mIsHost)
        {
            HostRoute(w.mBuf, from, to, mMachine);
        }
        else
        {
            SendReliable(LinkTo(mHostAddr), w.mBuf);
        }
        Pump();
        return DP_OK;
    }

    STDMETHOD(SendChatMessage)(DPID from, DPID to, DWORD, LPDPCHAT message)
    {
        if (!mOpen || !message)
        {
            return DPERR_INVALIDPARAMS;
        }
        Writer w;
        w.U8(kMsgChat);
        w.U32(from);
        w.U32(to);
        w.Str(FromWide(message->lpszMessage));
        if (mIsHost)
        {
            HostRoute(w.mBuf, from, to, mMachine);
        }
        else
        {
            SendReliable(LinkTo(mHostAddr), w.mBuf);
        }
        return DP_OK;
    }

    STDMETHOD(Receive)(LPDPID pFrom, LPDPID pTo, DWORD, LPVOID pData, LPDWORD pSize)
    {
        Pump();
        if (mInbox.empty())
        {
            return DPERR_NOMESSAGES;
        }
        Incoming& m = mInbox.front();
        if (!pSize)
        {
            return DPERR_INVALIDPARAMS;
        }
        if (!pData || *pSize < m.mBytes.size())
        {
            *pSize = (DWORD)m.mBytes.size();
            return DPERR_BUFFERTOOSMALL;
        }
        uint8_t* p = static_cast<uint8_t*>(pData);
        memcpy(p, m.mBytes.data(), m.mBytes.size());
        // The system messages' pointers, stored as offsets from the start, made real in the game's buffer.
        for (uint32_t off : m.mPointers)
        {
            uint32_t rel;
            memcpy(&rel, p + off, 4);
            void* ptr = rel ? p + rel : 0;
            memcpy(p + off, &ptr, sizeof(ptr));
        }
        if (pFrom)
        {
            *pFrom = m.mFrom;
        }
        if (pTo)
        {
            *pTo = m.mTo;
        }
        *pSize = (DWORD)m.mBytes.size();
        mInbox.erase(mInbox.begin());
        return DP_OK;
    }

    STDMETHOD(GetMessageCount)(DPID, LPDWORD pCount)
    {
        Pump();
        if (pCount)
        {
            *pCount = (DWORD)mInbox.size();
        }
        return DP_OK;
    }

    // ---- what GTA2 does not use ----
    STDMETHOD(GetCaps)(LPDPCAPS, DWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(GetGroupName)(DPID, LPVOID, LPDWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(GetPlayerAddress)(DPID, LPVOID, LPDWORD) { return DPERR_UNAVAILABLE; }
    STDMETHOD(GetPlayerCaps)(DPID, LPDPCAPS, DWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(Initialize)(LPGUID) { return DP_OK; }
    STDMETHOD(SetGroupName)(DPID, LPDPNAME, DWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(SetPlayerName)(DPID, LPDPNAME, DWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(AddGroupToGroup)(DPID, DPID) { return DPERR_UNSUPPORTED; }
    STDMETHOD(CreateGroupInGroup)(DPID, LPDPID, LPDPNAME, LPVOID, DWORD, DWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(DeleteGroupFromGroup)(DPID, DPID) { return DPERR_UNSUPPORTED; }
    STDMETHOD(EnumGroupsInGroup)(DPID, LPGUID, LPDPENUMPLAYERSCALLBACK2, LPVOID, DWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(GetGroupConnectionSettings)(DWORD, DPID, LPVOID, LPDWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(SecureOpen)(LPCDPSESSIONDESC2, DWORD, LPCDPSECURITYDESC, LPCDPCREDENTIALS) { return DPERR_UNSUPPORTED; }
    STDMETHOD(SetGroupConnectionSettings)(DWORD, DPID, LPDPLCONNECTION) { return DPERR_UNSUPPORTED; }
    STDMETHOD(StartSession)(DWORD, DPID) { return DPERR_UNSUPPORTED; }
    STDMETHOD(GetGroupFlags)(DPID, LPDWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(GetGroupParent)(DPID, LPDPID) { return DPERR_UNSUPPORTED; }
    STDMETHOD(GetPlayerAccount)(DPID, DWORD, LPVOID, LPDWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(GetPlayerFlags)(DPID, LPDWORD) { return DPERR_UNSUPPORTED; }

    // Bots: players of their own machines (kBotMachine and up) that the host makes, as if they had joined; what is
    // sent to them goes nowhere, and their inputs come from the game (port/src/net_bots.cpp).
    DPID AddBot(const std::u16string& name, DPID group)
    {
        if (!mOpen || !mIsHost)
        {
            return 0;
        }
        const uint32_t machine = kBotMachine + mNextBot++;
        const DPID id = HostCreatePlayer(name, std::vector<uint8_t>(), machine);
        Writer w;
        w.U8(kOpAddToGroup);
        w.U32(group);
        w.U32(id);
        HostApplyOp(w.mBuf, machine);
        return id;
    }

    void RemoveBot(DPID id)
    {
        auto it = mPlayers.find(id);
        if (!mOpen || !mIsHost || it == mPlayers.end() || it->second.mMachine < kBotMachine)
        {
            return;
        }
        const uint32_t machine = it->second.mMachine;
        for (auto& g : mGroups)
        {
            if (g.second.mMembers.count(id))
            {
                Writer w;
                w.U8(kOpDeleteFromGroup);
                w.U32(g.first);
                w.U32(id);
                HostApplyOp(w.mBuf, machine);
            }
        }
        Writer w;
        w.U8(kOpDestroyPlayer);
        w.U32(id);
        HostApplyOp(w.mBuf, machine);
    }

  private:
    static const uint32_t kBotMachine = 1000;
    uint32_t mNextBot = 0;

    struct Found
    {
        Addr mHost;
        GUID mInstance, mApp;
        uint32_t mFlags = 0, mMax = 0, mCurrent = 0;
        std::u16string mName;
        uint32_t mSeen = 0;
    };
    struct GuidLess
    {
        bool operator()(const GUID& a, const GUID& b) const { return memcmp(&a, &b, sizeof(GUID)) < 0; }
    };
    struct Desc
    {
        GUID mInstance = {}, mApp = {};
        uint32_t mFlags = 0, mMax = 6;
        std::u16string mName;
    };

    ULONG mRefs = 1;
    PortNet::Transport* mpTransport = 0;
    bool mOpen = false;
    bool mIsHost = false;
    uint32_t mMachine = 0;
    uint32_t mNextMachine = 2;
    Addr mHostAddr = {};
    Desc mDesc;
    GUID mEnumApp = {};
    std::map<GUID, Found, GuidLess> mFound;
    std::map<Addr, Link> mLinks;
    std::map<DPID, Player> mPlayers;
    std::map<DPID, Group> mGroups;
    std::set<DPID> mLocalPlayers;
    std::vector<Incoming> mInbox;
    DPID mNextPlayer = 0x10000001;
    DPID mNextGroup = 0x20000001;
    uint32_t mNextRequest = 0;
    uint32_t mReplyRequest = 0;
    DPID mReplyId = 0;
    int mJoinResult = -1;
    bool mLostReported = false;

    static std::string Narrow(const std::u16string& s)
    {
        std::string out;
        for (char16_t c : s)
        {
            out.push_back(c < 128 ? (char)c : '?');
        }
        return out;
    }

    static void SleepBriefly()
    {
        Sleep(5);
    }

    template <typename F>
    bool WaitFor(F done)
    {
        const uint32_t until = NowMs() + kBlockingTimeoutMs;
        while (!done())
        {
            if ((int32_t)(NowMs() - until) >= 0)
            {
                return false;
            }
            Pump();
            if (done())
            {
                break;
            }
            SleepBriefly();
        }
        return true;
    }

    static HRESULT CopyOut(const std::vector<uint8_t>& data, LPVOID pData, LPDWORD pSize)
    {
        if (!pSize)
        {
            return DPERR_INVALIDPARAMS;
        }
        if (!pData || *pSize < data.size())
        {
            *pSize = (DWORD)data.size();
            return DPERR_BUFFERTOOSMALL;
        }
        if (!data.empty())
        {
            memcpy(pData, data.data(), data.size());
        }
        *pSize = (DWORD)data.size();
        return DP_OK;
    }

    static BOOL CallBack(LPDPENUMPLAYERSCALLBACK2 callback, DPID id, DWORD type, const std::u16string& name, LPVOID context)
    {
        std::vector<wchar_t> s(name.begin(), name.end());
        s.push_back(0);
        DPNAME n;
        memset(&n, 0, sizeof(n));
        n.dwSize = sizeof(n);
        n.lpszShortName = s.data();
        return callback(id, type, &n, 0, context);
    }

    // ---- links ----
    Link& LinkTo(const Addr& addr)
    {
        Link& l = mLinks[addr];
        if (!l.mLastHeard)
        {
            l.mAddr = addr;
            l.mLastHeard = NowMs();
        }
        return l;
    }

    void SendRaw(const Addr& to, const std::vector<uint8_t>& dg)
    {
        if (mpTransport)
        {
            mpTransport->SendTo(to, dg.data(), (int)dg.size());
        }
    }

    void SendReliable(Link& l, const std::vector<uint8_t>& msg)
    {
        Writer w;
        w.U8(kMagic0);
        w.U8(kMagic1);
        w.U8(kVersion);
        w.U8(kDgReliable);
        const uint32_t seq = l.mNextSend++;
        w.U32(seq);
        w.Bytes(msg.data(), msg.size());
        if (w.mBuf.size() > (size_t)PortNet::kMaxDatagram)
        {
            fprintf(stderr, "dplay: a message of %u bytes is over the datagram limit, dropped\n", (unsigned)msg.size());
            return;
        }
        Link::Pending& p = l.mUnacked[seq];
        p.mDatagram = w.mBuf;
        p.mSentAt = NowMs();
        l.mLastSent = p.mSentAt;
        SendRaw(l.mAddr, w.mBuf);
    }

    void SendSmall(const Addr& to, uint8_t kind, const std::vector<uint8_t>& body = std::vector<uint8_t>())
    {
        Writer w;
        w.U8(kMagic0);
        w.U8(kMagic1);
        w.U8(kVersion);
        w.U8(kind);
        w.Bytes(body.data(), body.size());
        SendRaw(to, w.mBuf);
    }

    void SendDiscover()
    {
        if (!mpTransport)
        {
            return;
        }
        Writer w;
        w.U8(kMagic0);
        w.U8(kMagic1);
        w.U8(kVersion);
        w.U8(kDgDiscover);
        w.Guid(mEnumApp);
        mpTransport->SendDiscovery(w.mBuf.data(), (int)w.mBuf.size());
    }

    // Reads every datagram waiting, sends again what was not acked, keeps the links alive and drops dead ones.
    void Pump()
    {
        if (!mpTransport)
        {
            return;
        }
        uint8_t buf[PortNet::kMaxDatagram + 64];
        Addr from;
        int n;
        while ((n = mpTransport->Receive(&from, buf, sizeof(buf))) > 0)
        {
            OnDatagram(from, buf, n);
        }
        const uint32_t now = NowMs();
        std::vector<Addr> dead;
        for (auto& it : mLinks)
        {
            Link& l = it.second;
            for (auto& u : l.mUnacked)
            {
                if (now - u.second.mSentAt >= kResendMs)
                {
                    u.second.mSentAt = now;
                    l.mLastSent = now;
                    SendRaw(l.mAddr, u.second.mDatagram);
                }
            }
            if (mOpen && now - l.mLastSent >= kKeepAliveMs)
            {
                l.mLastSent = now;
                SendSmall(l.mAddr, kDgKeepAlive);
            }
            if (mOpen && now - l.mLastHeard > kLinkTimeoutMs)
            {
                dead.push_back(it.first);
            }
        }
        for (const Addr& a : dead)
        {
            OnLinkLost(a);
        }
    }

    void OnDatagram(const Addr& from, const uint8_t* p, int n)
    {
        if (n < 4 || p[0] != kMagic0 || p[1] != kMagic1 || p[2] != kVersion)
        {
            return;
        }
        Reader r(p + 4, n - 4);
        switch (p[3])
        {
            case kDgDiscover:
            {
                const GUID app = r.Guid();
                if (r.mOk && mOpen && mIsHost && app == mDesc.mApp)
                {
                    Writer w;
                    w.Guid(mDesc.mInstance);
                    w.Guid(mDesc.mApp);
                    w.U32(mDesc.mFlags);
                    w.U32(mDesc.mMax);
                    w.U32((uint32_t)mPlayers.size());
                    w.Str(mDesc.mName);
                    SendSmall(from, kDgSession, w.mBuf);
                }
                break;
            }
            case kDgSession:
            {
                Found f;
                f.mHost = from;
                f.mInstance = r.Guid();
                f.mApp = r.Guid();
                f.mFlags = r.U32();
                f.mMax = r.U32();
                f.mCurrent = r.U32();
                f.mName = r.Str();
                f.mSeen = NowMs();
                if (r.mOk && f.mApp == mEnumApp)
                {
                    mFound[f.mInstance] = f;
                }
                break;
            }
            case kDgAck:
            {
                const uint32_t seq = r.U32();
                auto it = mLinks.find(from);
                if (r.mOk && it != mLinks.end())
                {
                    it->second.mUnacked.erase(seq);
                    it->second.mLastHeard = NowMs();
                }
                break;
            }
            case kDgKeepAlive:
            {
                auto it = mLinks.find(from);
                if (it != mLinks.end())
                {
                    it->second.mLastHeard = NowMs();
                }
                break;
            }
            case kDgReliable:
            {
                const uint32_t seq = r.U32();
                if (!r.mOk)
                {
                    break;
                }
                // A host takes links from anyone; a client only from its host.
                if (!mIsHost && from != mHostAddr)
                {
                    break;
                }
                Link& l = LinkTo(from);
                l.mLastHeard = NowMs();
                Writer ack;
                ack.U32(seq);
                SendSmall(from, kDgAck, ack.mBuf);
                if (seq < l.mNextRecv)
                {
                    break; // a resend of one delivered
                }
                l.mEarly[seq].assign(r.mP, r.mP + r.mLeft);
                while (true)
                {
                    auto it = l.mEarly.find(l.mNextRecv);
                    if (it == l.mEarly.end())
                    {
                        break;
                    }
                    std::vector<uint8_t> msg;
                    msg.swap(it->second);
                    l.mEarly.erase(it);
                    l.mNextRecv++;
                    OnMessage(from, msg);
                    // The link may be gone (a client dropped).
                    if (mLinks.find(from) == mLinks.end())
                    {
                        return;
                    }
                }
                break;
            }
        }
    }

    // ---- messages ----
    void OnMessage(const Addr& from, const std::vector<uint8_t>& msg)
    {
        if (msg.empty())
        {
            return;
        }
        Reader r(msg.data() + 1, msg.size() - 1);
        Link& l = mLinks[from];
        if (mIsHost)
        {
            switch (msg[0])
            {
                case kMsgJoin:
                {
                    const GUID instance = r.Guid();
                    Writer w;
                    w.U8(kMsgJoined);
                    const bool ok = r.mOk && mOpen && instance == mDesc.mInstance && !(mDesc.mFlags & DPSESSION_JOINDISABLED) &&
                                    mPlayers.size() < mDesc.mMax;
                    w.U8(ok ? 1 : 0);
                    if (ok)
                    {
                        if (!l.mMachine)
                        {
                            l.mMachine = mNextMachine++;
                        }
                        w.U32(l.mMachine);
                        WriteState(w);
                    }
                    SendReliable(l, w.mBuf);
                    break;
                }
                case kMsgCreatePlayer:
                {
                    const uint32_t req = r.U32();
                    const std::u16string name = r.Str();
                    const std::vector<uint8_t> data = r.Blob();
                    if (!r.mOk || !l.mMachine)
                    {
                        break;
                    }
                    const DPID id = HostCreatePlayer(name, data, l.mMachine);
                    Writer w;
                    w.U8(kMsgPlayerId);
                    w.U32(req);
                    w.U32(id);
                    SendReliable(l, w.mBuf);
                    break;
                }
                case kMsgCreateGroup:
                {
                    const uint32_t req = r.U32();
                    const std::u16string name = r.Str();
                    const std::vector<uint8_t> data = r.Blob();
                    if (!r.mOk || !l.mMachine)
                    {
                        break;
                    }
                    const DPID id = HostCreateGroup(name, data, l.mMachine);
                    Writer w;
                    w.U8(kMsgGroupId);
                    w.U32(req);
                    w.U32(id);
                    SendReliable(l, w.mBuf);
                    break;
                }
                case kMsgOp:
                    if (l.mMachine)
                    {
                        HostApplyOp(std::vector<uint8_t>(msg.begin() + 1, msg.end()), l.mMachine);
                    }
                    break;
                case kMsgApp:
                case kMsgChat:
                {
                    const DPID fromId = r.U32();
                    const DPID to = r.U32();
                    if (r.mOk && l.mMachine)
                    {
                        HostRoute(msg, fromId, to, l.mMachine);
                    }
                    break;
                }
                case kMsgLeave:
                    OnLinkLost(from);
                    break;
            }
            return;
        }
        switch (msg[0])
        {
            case kMsgJoined:
            {
                const uint8_t ok = r.U8();
                if (ok)
                {
                    mMachine = r.U32();
                    ReadState(r);
                }
                mJoinResult = r.mOk && ok ? 1 : 0;
                break;
            }
            case kMsgPlayerId:
            case kMsgGroupId:
            {
                const uint32_t req = r.U32();
                const DPID id = r.U32();
                if (r.mOk && req == mReplyRequest)
                {
                    mReplyId = id;
                }
                break;
            }
            case kMsgEvent:
                ApplyEvent(std::vector<uint8_t>(msg.begin() + 1, msg.end()));
                break;
            case kMsgApp:
            {
                const DPID fromId = r.U32();
                const DPID to = r.U32();
                const std::vector<uint8_t> data = r.Blob();
                if (r.mOk)
                {
                    Deliver(fromId, to, data);
                }
                break;
            }
            case kMsgChat:
            {
                const DPID fromId = r.U32();
                const DPID to = r.U32();
                const std::u16string text = r.Str();
                if (r.mOk)
                {
                    DeliverChat(fromId, to, text);
                }
                break;
            }
        }
    }

    // ---- the host's side ----
    DPID HostCreatePlayer(const std::u16string& name, const std::vector<uint8_t>& data, uint32_t machine)
    {
        const DPID id = mNextPlayer++;
        Writer w;
        w.U8(kEvCreatePlayer);
        w.U32(machine);
        w.U32(id);
        w.Str(name);
        w.Blob(data);
        HostBroadcastEvent(w.mBuf);
        if (machine == mMachine)
        {
            mLocalPlayers.insert(id);
        }
        return id;
    }

    DPID HostCreateGroup(const std::u16string& name, const std::vector<uint8_t>& data, uint32_t machine)
    {
        const DPID id = mNextGroup++;
        Writer w;
        w.U8(kEvCreateGroup);
        w.U32(machine);
        w.U32(id);
        w.Str(name);
        w.Blob(data);
        HostBroadcastEvent(w.mBuf);
        return id;
    }

    // An operation, from this machine or a client's: checked, then out to everyone as an event (actor first).
    void HostApplyOp(const std::vector<uint8_t>& op, uint32_t machine)
    {
        if (op.empty())
        {
            return;
        }
        Writer w;
        w.U8(op[0]);
        w.U32(machine);
        w.Bytes(op.data() + 1, op.size() - 1);
        HostBroadcastEvent(w.mBuf);
    }

    void HostBroadcastEvent(const std::vector<uint8_t>& ev)
    {
        ApplyEvent(ev);
        Writer w;
        w.U8(kMsgEvent);
        w.Bytes(ev.data(), ev.size());
        for (auto& it : mLinks)
        {
            if (it.second.mMachine)
            {
                SendReliable(it.second, w.mBuf);
            }
        }
    }

    // A message from a player to a player, a group or everyone (0): to each machine with a recipient but the sender's.
    void HostRoute(const std::vector<uint8_t>& msg, DPID from, DPID to, uint32_t senderMachine)
    {
        std::set<uint32_t> machines;
        for (DPID id : Recipients(from, to))
        {
            auto p = mPlayers.find(id);
            if (p != mPlayers.end())
            {
                machines.insert(p->second.mMachine);
            }
        }
        for (uint32_t m : machines)
        {
            if (m == senderMachine)
            {
                continue; // a machine's own players have it already (the bots' machines among them)
            }
            if (m == mMachine)
            {
                Reader r(msg.data() + 9, msg.size() - 9);
                if (msg[0] == kMsgApp)
                {
                    Deliver(from, to, r.Blob());
                }
                else
                {
                    DeliverChat(from, to, r.Str());
                }
                continue;
            }
            for (auto& it : mLinks)
            {
                if (it.second.mMachine == m)
                {
                    SendReliable(it.second, msg);
                }
            }
        }
    }

    std::vector<DPID> Recipients(DPID from, DPID to)
    {
        std::vector<DPID> out;
        if (to == 0)
        {
            for (auto& p : mPlayers)
            {
                if (p.first != from)
                {
                    out.push_back(p.first);
                }
            }
        }
        else if (mGroups.count(to))
        {
            for (DPID id : mGroups[to].mMembers)
            {
                if (id != from)
                {
                    out.push_back(id);
                }
            }
        }
        else if (mPlayers.count(to))
        {
            out.push_back(to);
        }
        return out;
    }

    // ---- state ----
    void WriteState(Writer& w)
    {
        w.U32(mDesc.mFlags);
        w.U32(mDesc.mMax);
        w.Str(mDesc.mName);
        w.U32((uint32_t)mPlayers.size());
        for (auto& p : mPlayers)
        {
            w.U32(p.first);
            w.U32(p.second.mMachine);
            w.Str(p.second.mName);
            w.Blob(p.second.mData);
        }
        w.U32((uint32_t)mGroups.size());
        for (auto& g : mGroups)
        {
            w.U32(g.first);
            w.Str(g.second.mName);
            w.Blob(g.second.mData);
            w.U32((uint32_t)g.second.mMembers.size());
            for (DPID id : g.second.mMembers)
            {
                w.U32(id);
            }
        }
    }

    void ReadState(Reader& r)
    {
        mPlayers.clear();
        mGroups.clear();
        mDesc.mFlags = r.U32();
        mDesc.mMax = r.U32();
        mDesc.mName = r.Str();
        const uint32_t np = r.U32();
        for (uint32_t i = 0; i < np && r.mOk; i++)
        {
            const DPID id = r.U32();
            Player& p = mPlayers[id];
            p.mMachine = r.U32();
            p.mName = r.Str();
            p.mData = r.Blob();
        }
        const uint32_t ng = r.U32();
        for (uint32_t i = 0; i < ng && r.mOk; i++)
        {
            const DPID id = r.U32();
            Group& g = mGroups[id];
            g.mName = r.Str();
            g.mData = r.Blob();
            const uint32_t nm = r.U32();
            for (uint32_t k = 0; k < nm && r.mOk; k++)
            {
                g.mMembers.insert(r.U32());
            }
        }
    }

    // An event: applied to this machine's copy, and reported to the game as DirectPlay reports it.
    void ApplyEvent(const std::vector<uint8_t>& ev)
    {
        if (ev.size() < 5)
        {
            return;
        }
        Reader r(ev.data() + 1, ev.size() - 1);
        const uint32_t actor = r.U32();
        const bool mine = actor == mMachine;
        switch (ev[0])
        {
            case kEvCreatePlayer:
            {
                const DPID id = r.U32();
                Player p;
                p.mMachine = actor;
                p.mName = r.Str();
                p.mData = r.Blob();
                if (!r.mOk)
                {
                    return;
                }
                mPlayers[id] = p;
                // Not to the machine that created it, as DirectPlay.
                if (!mine)
                {
                    SysCreate(DPPLAYERTYPE_PLAYER, id, p.mName, p.mData);
                }
                break;
            }
            case kEvCreateGroup:
            {
                const DPID id = r.U32();
                Group g;
                g.mName = r.Str();
                g.mData = r.Blob();
                if (!r.mOk)
                {
                    return;
                }
                mGroups[id] = g;
                if (!mine)
                {
                    SysCreate(DPPLAYERTYPE_GROUP, id, g.mName, g.mData);
                }
                break;
            }
            case kOpAddToGroup:
            case kOpDeleteFromGroup:
            {
                const DPID group = r.U32();
                const DPID player = r.U32();
                auto g = mGroups.find(group);
                if (!r.mOk || g == mGroups.end())
                {
                    return;
                }
                if (ev[0] == kOpAddToGroup)
                {
                    g->second.mMembers.insert(player);
                }
                else
                {
                    g->second.mMembers.erase(player);
                }
                // To every machine, the actor's too: GTA2 moves its own player into the group on it.
                SysGroupMember(ev[0] == kOpAddToGroup ? DPSYS_ADDPLAYERTOGROUP : DPSYS_DELETEPLAYERFROMGROUP, group, player);
                break;
            }
            case kOpDestroyPlayer:
            case kOpDestroyGroup:
            {
                const DPID id = r.U32();
                if (!r.mOk)
                {
                    return;
                }
                const bool group = ev[0] == kOpDestroyGroup;
                if (group)
                {
                    mGroups.erase(id);
                }
                else
                {
                    for (auto& g : mGroups)
                    {
                        g.second.mMembers.erase(id);
                    }
                    mPlayers.erase(id);
                    mLocalPlayers.erase(id);
                }
                if (!mine)
                {
                    SysDestroy(group ? DPPLAYERTYPE_GROUP : DPPLAYERTYPE_PLAYER, id);
                }
                break;
            }
            case kOpSetPlayerData:
            case kOpSetGroupData:
            {
                const DPID id = r.U32();
                const std::vector<uint8_t> data = r.Blob();
                if (!r.mOk)
                {
                    return;
                }
                const bool group = ev[0] == kOpSetGroupData;
                if (group && mGroups.count(id))
                {
                    mGroups[id].mData = data;
                }
                else if (!group && mPlayers.count(id))
                {
                    mPlayers[id].mData = data;
                }
                else
                {
                    return;
                }
                if (!mine)
                {
                    SysSetData(group ? DPPLAYERTYPE_GROUP : DPPLAYERTYPE_PLAYER, id, data);
                }
                break;
            }
            case kOpSessionDesc:
            {
                mDesc.mFlags = r.U32();
                mDesc.mMax = r.U32();
                mDesc.mName = r.Str();
                break;
            }
        }
    }

    // An operation from this machine: applied by the host (here, or sent to it).
    HRESULT Operate(const std::vector<uint8_t>& op)
    {
        if (!mOpen)
        {
            return DPERR_NOCONNECTION;
        }
        if (mIsHost)
        {
            HostApplyOp(op, mMachine);
        }
        else
        {
            Writer w;
            w.U8(kMsgOp);
            w.Bytes(op.data(), op.size());
            SendReliable(LinkTo(mHostAddr), w.mBuf);
            Pump();
        }
        return DP_OK;
    }

    HRESULT Op2(uint8_t kind, DPID a, DPID b)
    {
        Writer w;
        w.U8(kind);
        w.U32(a);
        if (kind == kOpAddToGroup || kind == kOpDeleteFromGroup)
        {
            w.U32(b);
        }
        return Operate(w.mBuf);
    }

    // ---- what the game receives ----
    DPID LocalPlayer() const { return mLocalPlayers.empty() ? 0 : *mLocalPlayers.begin(); }

    void Deliver(DPID from, DPID to, const std::vector<uint8_t>& data)
    {
        Incoming m;
        m.mFrom = from;
        m.mTo = to;
        m.mBytes = data;
        mInbox.push_back(m);
    }

    // A system message: the fixed struct, then its strings and data, pointers stored as offsets (fixed by Receive).
    struct SysBuilder
    {
        Incoming mMsg;
        explicit SysBuilder(size_t fixed) { mMsg.mBytes.assign((fixed + 3) & ~(size_t)3, 0); }
        uint8_t* At(size_t off) { return mMsg.mBytes.data() + off; }
        void Set32(size_t off, uint32_t v) { memcpy(At(off), &v, 4); }
        // Appends bytes (aligned to 4) and points the field at off to them.
        void Point(size_t off, const void* p, size_t n)
        {
            const size_t at = mMsg.mBytes.size();
            mMsg.mBytes.resize(at + ((n + 3) & ~(size_t)3), 0);
            if (n)
            {
                memcpy(mMsg.mBytes.data() + at, p, n);
            }
            Set32(off, (uint32_t)at);
            mMsg.mPointers.push_back((uint32_t)off);
        }
        void PointString(size_t off, const std::u16string& s)
        {
            std::vector<wchar_t> w(s.begin(), s.end());
            w.push_back(0);
            Point(off, w.data(), w.size() * sizeof(wchar_t));
        }
    };

    void Queue(SysBuilder& b)
    {
        b.mMsg.mFrom = 0; // DPID_SYSMSG
        b.mMsg.mTo = LocalPlayer();
        mInbox.push_back(b.mMsg);
    }

#define FIELD(type, member) offsetof(type, member)
    void SysCreate(DWORD type, DPID id, const std::u16string& name, const std::vector<uint8_t>& data)
    {
        SysBuilder b(sizeof(DPMSG_CREATEPLAYERORGROUP));
        DPMSG_CREATEPLAYERORGROUP* m = reinterpret_cast<DPMSG_CREATEPLAYERORGROUP*>(b.At(0));
        m->dwType = DPSYS_CREATEPLAYERORGROUP;
        m->dwPlayerType = type;
        m->dpId = id;
        m->dwCurrentPlayers = (DWORD)mPlayers.size();
        m->dwDataSize = (DWORD)data.size();
        m->dpnName.dwSize = sizeof(DPNAME);
        b.Point(FIELD(DPMSG_CREATEPLAYERORGROUP, lpData), data.data(), data.size());
        b.PointString(FIELD(DPMSG_CREATEPLAYERORGROUP, dpnName) + FIELD(DPNAME, lpszShortName), name);
        Queue(b);
    }

    void SysGroupMember(DWORD type, DPID group, DPID player)
    {
        SysBuilder b(sizeof(DPMSG_ADDPLAYERTOGROUP));
        DPMSG_ADDPLAYERTOGROUP* m = reinterpret_cast<DPMSG_ADDPLAYERTOGROUP*>(b.At(0));
        m->dwType = type;
        m->dpIdGroup = group;
        m->dpIdPlayer = player;
        Queue(b);
    }

    void SysDestroy(DWORD type, DPID id)
    {
        SysBuilder b(sizeof(DPMSG_DESTROYPLAYERORGROUP));
        DPMSG_DESTROYPLAYERORGROUP* m = reinterpret_cast<DPMSG_DESTROYPLAYERORGROUP*>(b.At(0));
        m->dwType = DPSYS_DESTROYPLAYERORGROUP;
        m->dwPlayerType = type;
        m->dpId = id;
        m->dpnName.dwSize = sizeof(DPNAME);
        Queue(b);
    }

    void SysSetData(DWORD type, DPID id, const std::vector<uint8_t>& data)
    {
        SysBuilder b(sizeof(DPMSG_SETPLAYERORGROUPDATA));
        DPMSG_SETPLAYERORGROUPDATA* m = reinterpret_cast<DPMSG_SETPLAYERORGROUPDATA*>(b.At(0));
        m->dwType = DPSYS_SETPLAYERORGROUPDATA;
        m->dwPlayerType = type;
        m->dpId = id;
        m->dwDataSize = (DWORD)data.size();
        b.Point(FIELD(DPMSG_SETPLAYERORGROUPDATA, lpData), data.data(), data.size());
        Queue(b);
    }

    void DeliverChat(DPID from, DPID to, const std::u16string& text)
    {
        SysBuilder b(sizeof(DPMSG_CHAT) + sizeof(DPCHAT));
        DPMSG_CHAT* m = reinterpret_cast<DPMSG_CHAT*>(b.At(0));
        m->dwType = DPSYS_CHAT;
        m->idFromPlayer = from;
        m->idToPlayer = mPlayers.count(to) ? to : 0;
        m->idToGroup = mGroups.count(to) ? to : 0;
        // The DPCHAT right after the message, its text after both.
        const size_t chat = (sizeof(DPMSG_CHAT) + 3) & ~(size_t)3;
        DPCHAT c;
        memset(&c, 0, sizeof(c));
        c.dwSize = sizeof(DPCHAT);
        memcpy(b.At(chat), &c, sizeof(c));
        b.Set32(FIELD(DPMSG_CHAT, lpChat), (uint32_t)chat);
        b.mMsg.mPointers.push_back((uint32_t)FIELD(DPMSG_CHAT, lpChat));
        b.PointString(chat + FIELD(DPCHAT, lpszMessage), text);
        Queue(b);
    }

    void SysSessionLost()
    {
        SysBuilder b(sizeof(DPMSG_GENERIC));
        reinterpret_cast<DPMSG_GENERIC*>(b.At(0))->dwType = DPSYS_SESSIONLOST;
        Queue(b);
    }
#undef FIELD

    // ---- leaving ----
    void OnLinkLost(const Addr& addr)
    {
        auto it = mLinks.find(addr);
        if (it == mLinks.end())
        {
            return;
        }
        const uint32_t machine = it->second.mMachine;
        mLinks.erase(it);
        if (mIsHost)
        {
            // Its players leave the groups and the session, as DirectPlay reports a dropped player.
            std::vector<DPID> gone;
            for (auto& p : mPlayers)
            {
                if (p.second.mMachine == machine)
                {
                    gone.push_back(p.first);
                }
            }
            for (DPID id : gone)
            {
                for (auto& g : mGroups)
                {
                    if (g.second.mMembers.count(id))
                    {
                        HostApplyOp(std::vector<uint8_t>{kOpDeleteFromGroup, (uint8_t)g.first, (uint8_t)(g.first >> 8),
                                                         (uint8_t)(g.first >> 16), (uint8_t)(g.first >> 24), (uint8_t)id,
                                                         (uint8_t)(id >> 8), (uint8_t)(id >> 16), (uint8_t)(id >> 24)},
                                    machine);
                    }
                }
                HostApplyOp(std::vector<uint8_t>{kOpDestroyPlayer, (uint8_t)id, (uint8_t)(id >> 8), (uint8_t)(id >> 16), (uint8_t)(id >> 24)},
                            machine);
            }
            fprintf(stderr, "dplay: machine %u left\n", (unsigned)machine);
        }
        else if (addr == mHostAddr && mOpen && !mLostReported)
        {
            mLostReported = true;
            fprintf(stderr, "dplay: the host is gone\n");
            SysSessionLost();
        }
    }

    void CloseSession(bool tell)
    {
        if (tell && mOpen && !mIsHost && mLinks.count(mHostAddr))
        {
            Writer w;
            w.U8(kMsgLeave);
            SendReliable(mLinks[mHostAddr], w.mBuf);
            // A little while for it to go out.
            const uint32_t until = NowMs() + 300;
            while ((int32_t)(NowMs() - until) < 0 && !mLinks[mHostAddr].mUnacked.empty())
            {
                Pump();
                SleepBriefly();
            }
        }
        mOpen = false;
        mIsHost = false;
        mLinks.clear();
        mPlayers.clear();
        mGroups.clear();
        mLocalPlayers.clear();
        mInbox.clear();
        mLostReported = false;
        mDesc = Desc();
    }
};

// ---- the lobby: compound addresses ----
class PortDirectPlayLobby : public IDirectPlayLobby2
{
  public:
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv)
    {
        if (riid == IID_IUnknown || riid == IID_IDirectPlayLobby || riid == IID_IDirectPlayLobby2)
        {
            AddRef();
            *ppv = this;
            return S_OK;
        }
        *ppv = 0;
        return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)() { return ++mRefs; }
    STDMETHOD_(ULONG, Release)()
    {
        const ULONG n = --mRefs;
        if (!n)
        {
            delete this;
        }
        return n;
    }

    // As DirectPlay's: each element its GUID, its size and its data.
    STDMETHOD(CreateCompoundAddress)(LPCDPCOMPOUNDADDRESSELEMENT elements, DWORD count, LPVOID pAddress, LPDWORD pSize)
    {
        if (!pSize || (!elements && count))
        {
            return DPERR_INVALIDPARAMS;
        }
        DWORD total = 24;
        for (DWORD i = 0; i < count; i++)
        {
            total += 20 + elements[i].dwDataSize;
        }
        Writer w;
        w.Guid(kTotalSizeGuid);
        w.U32(4);
        w.U32(total);
        for (DWORD i = 0; i < count; i++)
        {
            w.Guid(elements[i].guidDataType);
            w.U32(elements[i].dwDataSize);
            w.Bytes(elements[i].lpData, elements[i].dwDataSize);
        }
        if (!pAddress || *pSize < w.mBuf.size())
        {
            *pSize = (DWORD)w.mBuf.size();
            return DPERR_BUFFERTOOSMALL;
        }
        memcpy(pAddress, w.mBuf.data(), w.mBuf.size());
        *pSize = (DWORD)w.mBuf.size();
        return DP_OK;
    }

    STDMETHOD(EnumAddress)(LPDPENUMADDRESSCALLBACK callback, LPCVOID pAddress, DWORD size, LPVOID context)
    {
        Reader r(pAddress, size);
        while (r.mLeft >= 20)
        {
            const GUID type = r.Guid();
            const uint32_t n = r.U32();
            if (!r.Need(n))
            {
                break;
            }
            std::vector<uint8_t> data(r.mP, r.mP + n);
            r.mP += n;
            r.mLeft -= n;
            if (type == kTotalSizeGuid)
            {
                continue;
            }
            if (!callback(type, n, data.data(), context))
            {
                break;
            }
        }
        return DP_OK;
    }

    STDMETHOD(Connect)(DWORD, LPDIRECTPLAY2*, IUnknown*) { return DPERR_UNSUPPORTED; }
    STDMETHOD(CreateAddress)(REFGUID sp, REFGUID type, LPCVOID pData, DWORD size, LPVOID pAddress, LPDWORD pSize)
    {
        DPCOMPOUNDADDRESSELEMENT e[2];
        e[0].guidDataType = DPAID_ServiceProvider;
        e[0].dwDataSize = sizeof(GUID);
        e[0].lpData = const_cast<GUID*>(&sp);
        e[1].guidDataType = type;
        e[1].dwDataSize = size;
        e[1].lpData = const_cast<LPVOID>(pData);
        return CreateCompoundAddress(e, 2, pAddress, pSize);
    }
    STDMETHOD(EnumAddressTypes)(LPDPLENUMADDRESSTYPESCALLBACK, REFGUID, LPVOID, DWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(EnumLocalApplications)(LPDPLENUMLOCALAPPLICATIONSCALLBACK, LPVOID, DWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(GetConnectionSettings)(DWORD, LPVOID, LPDWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(ReceiveLobbyMessage)(DWORD, DWORD, LPDWORD, LPVOID, LPDWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(RunApplication)(DWORD, LPDWORD, LPDPLCONNECTION, HANDLE) { return DPERR_UNSUPPORTED; }
    STDMETHOD(SendLobbyMessage)(DWORD, DWORD, LPVOID, DWORD) { return DPERR_UNSUPPORTED; }
    STDMETHOD(SetConnectionSettings)(DWORD, DWORD, LPDPLCONNECTION) { return DPERR_UNSUPPORTED; }
    STDMETHOD(SetLobbyMessageEvent)(DWORD, DWORD, HANDLE) { return DPERR_UNSUPPORTED; }

  private:
    ULONG mRefs = 1;
};
} // namespace

const GUID& port_DirectPlayAdhocGuid()
{
    return kAdhocSpGuid;
}

const GUID& port_DirectPlayLocalGuid()
{
    return kLocalSpGuid;
}

DWORD port_DirectPlayAddBot(const wchar_t* pName, DWORD group)
{
    return sCurrent ? sCurrent->AddBot(FromWide(pName), group) : 0;
}

void port_DirectPlayRemoveBot(DWORD id)
{
    if (sCurrent)
    {
        sCurrent->RemoveBot(id);
    }
}

// For compat's CoCreateInstance (kernel.cpp) and DirectPlayLobbyCreateW (dll.cpp).
HRESULT port_CreateDirectPlay(REFIID riid, LPVOID* ppv)
{
    PortDirectPlay* p = new PortDirectPlay;
    const HRESULT hr = p->QueryInterface(riid, ppv);
    p->Release();
    return hr;
}

HRESULT port_CreateDirectPlayLobby(LPDIRECTPLAYLOBBY* ppLobby)
{
    *ppLobby = new PortDirectPlayLobby;
    return DP_OK;
}
