// Service HLE des sockets (bsd:u / bsd:s), numérotation Switch 1 (+ 36 = initialisation Switch 2), et résolution de
// noms (sfdnsres).
//
// Hors ligne (par défaut) : les sockets existent mais ne se connectent jamais (réseau injoignable), sauf la boucle
// locale TCP entre sockets du jeu. Les eventfd sont réels (compteur), et poll() bloque jusqu'à l'expiration du délai ou
// l'écriture d'un eventfd surveillé : c'est ce dont a besoin une boucle d'événements de type libuv.
//
// Réseau réel (greffon, net_enable(SAR_NET_OUTBOUND) : plugin.cpp, docs/PLUGIN-ABI.md) : une socket du jeu reçoit une
// socket de l'hôte (Winsock, POSIX) au premier usage qui sort du jeu : connect TCP vers une adresse où aucune socket
// du jeu n'écoute (127.0.0.1 compris : un serveur local hors du jeu), bind / sendto UDP. L'écoute TCP reste la boucle
// locale du jeu. Les appels bloquants se font sans tenir le verrou des sockets. sfdnsres résout par l'hôte (IPv4).
// errno numérotés comme Linux : le SDK de la Switch 2 range l'errno rendu par le service tel quel dans celui de la
// bibliothèque C (nn::socket::detail::Recv, SendMMsg… : « *__errno_location() = errno » ; GetLastError le relit), et le
// code du jeu (gRPC) le compare aux valeurs de Linux (EAGAIN 11) ; le SDK lui-même y écrit 90 (EMSGSIZE) et 95
// (EOPNOTSUPP). Les familles d'adresses et sockaddr restent ceux de FreeBSD (AF_INET6 28, octet sin_len).
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#undef GPTR   // (winbase.h) : cpu.h a le sien
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "plugin.h"
#include "svc_util.h"

#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <deque>
#include <set>
#include <thread>

namespace hos {
namespace {

enum : int32_t { E_INTR = 4, E_NOENT = 2, E_BADF = 9, E_INVAL = 22, E_PIPE = 32, E_AGAIN = 11, E_INPROGRESS = 115,
                 E_ALREADY = 114, E_MSGSIZE = 90, E_NOTSUP = 95, E_AFNOSUPPORT = 97, E_ADDRINUSE = 98,
                 E_ADDRNOTAVAIL = 99, E_NETDOWN = 100, E_NETUNREACH = 101, E_CONNABORTED = 103, E_CONNRESET = 104,
                 E_NOBUFS = 105, E_ISCONN = 106, E_NOTCONN = 107, E_SHUTDOWN = 108, E_TIMEDOUT = 110,
                 E_CONNREFUSED = 111, E_HOSTUNREACH = 113 };
constexpr int32_t AF_INET6_JEU = 28;           // AF_INET6 de FreeBSD, celui du jeu
constexpr int32_t O_NONBLOCK_JEU = 0x800;      // O_NONBLOCK passé par le jeu à Fcntl (4 : celui de FreeBSD, accepté aussi)

#ifdef _WIN32
using HSock = SOCKET;
constexpr HSock SANS = INVALID_SOCKET;
int derniere_erreur() { return WSAGetLastError(); }
void fermer(HSock s) { closesocket(s); }
#else
using HSock = int;
constexpr HSock SANS = -1;
int derniere_erreur() { return errno; }
void fermer(HSock s) { close(s); }
#endif

// erreur de l'hôte → errno du jeu (numérotation Linux)
int32_t errno_jeu(int e) {
#ifdef _WIN32
    switch (e) {
    case WSAEWOULDBLOCK: return E_AGAIN;
    case WSAEINPROGRESS: return E_INPROGRESS;
    case WSAEALREADY: return E_ALREADY;
    case WSAEMSGSIZE: return E_MSGSIZE;
    case WSAEADDRINUSE: return E_ADDRINUSE;
    case WSAEADDRNOTAVAIL: return E_ADDRNOTAVAIL;
    case WSAENETDOWN: return E_NETDOWN;
    case WSAENETUNREACH: return E_NETUNREACH;
    case WSAECONNABORTED: return E_CONNABORTED;
    case WSAECONNRESET: return E_CONNRESET;
    case WSAENOBUFS: return E_NOBUFS;
    case WSAEISCONN: return E_ISCONN;
    case WSAENOTCONN: return E_NOTCONN;
    case WSAESHUTDOWN: return E_SHUTDOWN;
    case WSAETIMEDOUT: return E_TIMEDOUT;
    case WSAECONNREFUSED: return E_CONNREFUSED;
    case WSAEHOSTUNREACH: return E_HOSTUNREACH;
    case WSAEINTR: return E_INTR;
    case WSAEINVAL: return E_INVAL;
    default: return E_INVAL;
    }
#else
    switch (e) {
    case EAGAIN: return E_AGAIN;
    case EINPROGRESS: return E_INPROGRESS;
    case EALREADY: return E_ALREADY;
    case EMSGSIZE: return E_MSGSIZE;
    case EADDRINUSE: return E_ADDRINUSE;
    case EADDRNOTAVAIL: return E_ADDRNOTAVAIL;
    case ENETDOWN: return E_NETDOWN;
    case ENETUNREACH: return E_NETUNREACH;
    case ECONNABORTED: return E_CONNABORTED;
    case ECONNRESET: return E_CONNRESET;
    case ENOBUFS: return E_NOBUFS;
    case EISCONN: return E_ISCONN;
    case ENOTCONN: return E_NOTCONN;
    case ESHUTDOWN: return E_SHUTDOWN;
    case ETIMEDOUT: return E_TIMEDOUT;
    case ECONNREFUSED: return E_CONNREFUSED;
    case EHOSTUNREACH: return E_HOSTUNREACH;
    case EPIPE: return E_PIPE;
    case EINTR: return E_INTR;
    default: return E_INVAL;
    }
#endif
}

bool sortant() { return (plugin_reseau() & RESEAU_SORTANT) != 0; }

void winsock() {
#ifdef _WIN32
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA d;
        const int r = WSAStartup(MAKEWORD(2, 2), &d);
        HLOG("bsd", "Winsock %s", r ? "failed to start" : "started (real network for a plugin)");
    });
#endif
}

struct Fd {
    bool eventfd = false;
    uint64_t counter = 0;
    bool semaphore = false;
    bool failed_connect = false;
    int32_t type = 1;               // 1 SOCK_STREAM, 2 SOCK_DGRAM (Socket : a1)
    bool nonblock = false;          // Fcntl O_NONBLOCK, Ioctl FIONBIO
    int32_t fl = 0;                 // drapeaux de Fcntl F_SETFL, rendus tels quels par F_GETFL
    // boucle locale TCP
    uint8_t addr[16] = {};          // sockaddr_in lié (len, famille, port BE, adresse)
    bool bound = false, listening = false, connected = false, peer_closed = false;
    int32_t peer = -1;
    std::deque<int32_t> accept_q;
    std::deque<uint8_t> rx;
    // réseau réel : socket de l'hôte, et options données avant qu'elle existe
    HSock host = SANS;
    std::vector<std::pair<std::pair<int32_t, int32_t>, int32_t>> opts;
};
std::mutex g_lk;
std::condition_variable g_cv;
std::map<int32_t, Fd> g_fds;
int32_t g_next = 3;

struct PollFd {
    int32_t fd;
    int16_t events, revents;
};

void ret(Request& r, int32_t v, int32_t err) {
    r.push<int32_t>(v);
    r.push<int32_t>(err);
}

uint16_t g_port = 40000;
uint16_t port_of(const uint8_t* a) { return (uint16_t)((a[2] << 8) | a[3]); }

int16_t ready(const Fd& f, int16_t events) {
    int16_t re = 0;
    if (f.listening) {
        if ((events & 1) && !f.accept_q.empty()) re |= 1;
    } else if (f.connected) {
        if ((events & 1) && (!f.rx.empty() || f.peer_closed)) re |= 1;
        if (events & 4) re |= 4;
        if (f.peer_closed) re |= 0x10;
    } else if (f.eventfd) {
        if ((events & 1) && f.counter) re |= 1;   // POLLIN
        if (events & 4) re |= 4;                  // POLLOUT
    } else if (f.failed_connect) {
        re |= 4 | 8 | 0x10;                       // POLLOUT | POLLERR | POLLHUP
    }
    return re;
}

// ---------------------------------------------------------------- réseau réel : adresses, options, création
// sockaddr_in du jeu (BSD : longueur, famille, port BE, adresse) ↔ celui de l'hôte
sockaddr_in vers_hote(const uint8_t* a) {
    sockaddr_in s{};
    s.sin_family = AF_INET;
    memcpy(&s.sin_port, a + 2, 2);
    memcpy(&s.sin_addr, a + 4, 4);
    return s;
}
void vers_jeu(const sockaddr_in& s, uint8_t* a) {
    memset(a, 0, 16);
    a[0] = 16;
    a[1] = 2;
    memcpy(a + 2, &s.sin_port, 2);
    memcpy(a + 4, &s.sin_addr, 4);
}

void mode_non_bloquant(HSock h, bool nb) {
#ifdef _WIN32
    u_long v = nb ? 1 : 0;
    ioctlsocket(h, FIONBIO, &v);
#else
    const int fl = fcntl(h, F_GETFL, 0);
    fcntl(h, F_SETFL, nb ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
}

// option du jeu (niveau, nom FreeBSD) → option de l'hôte ; faux : ignorée (succès rendu au jeu)
bool option_hote(int32_t niveau, int32_t nom, int* hn, int* ho) {
    if (niveau == 1) {   // SOL_SOCKET de Linux (au cas où le jeu le passe) : SO_REUSEADDR 2, SO_BROADCAST 6, SO_SNDBUF 7,
        *hn = SOL_SOCKET;   // SO_RCVBUF 8, SO_KEEPALIVE 9
        switch (nom) {
        case 2: *ho = SO_REUSEADDR; return true;
        case 6: *ho = SO_BROADCAST; return true;
        case 7: *ho = SO_SNDBUF; return true;
        case 8: *ho = SO_RCVBUF; return true;
        case 9: *ho = SO_KEEPALIVE; return true;
        }
        return false;
    }
    if (niveau == 0xffff) {   // SOL_SOCKET de FreeBSD
        *hn = SOL_SOCKET;
        switch (nom) {
        case 0x4: *ho = SO_REUSEADDR; return true;
        case 0x8: *ho = SO_KEEPALIVE; return true;
        case 0x20: *ho = SO_BROADCAST; return true;
        case 0x1001: *ho = SO_SNDBUF; return true;
        case 0x1002: *ho = SO_RCVBUF; return true;
        }
        return false;
    }
    if (niveau == 6 && nom == 1) {   // IPPROTO_TCP, TCP_NODELAY
        *hn = IPPROTO_TCP;
        *ho = TCP_NODELAY;
        return true;
    }
    return false;
}
void appliquer_option(HSock h, int32_t niveau, int32_t nom, int32_t v) {
    int hn, ho;
    if (option_hote(niveau, nom, &hn, &ho)) setsockopt(h, hn, ho, (const char*)&v, sizeof v);
}

// socket de l'hôte de `f` (créée au premier besoin, sous g_lk), SANS si impossible
HSock hote_de(Fd& f) {
    if (f.host != SANS) return f.host;
    winsock();
    HSock h = socket(AF_INET, f.type == 2 ? SOCK_DGRAM : SOCK_STREAM, f.type == 2 ? IPPROTO_UDP : IPPROTO_TCP);
    if (h == SANS) {
        HLOG("bsd", "host socket refused (error %d)", derniere_erreur());
        return SANS;
    }
    for (auto& [k, v] : f.opts) appliquer_option(h, k.first, k.second, v);
    mode_non_bloquant(h, f.nonblock);
    f.host = h;
    return h;
}

// ---------------------------------------------------------------- réseau réel : attente (poll)
#ifdef _WIN32
using HPoll = WSAPOLLFD;
int hote_poll(HPoll* p, size_t n, int ms) { return WSAPoll(p, (ULONG)n, ms); }
#else
using HPoll = pollfd;
int hote_poll(HPoll* p, size_t n, int ms) { return poll(p, (nfds_t)n, ms); }
#endif
short evenements_hote(int16_t ev) {
    short h = 0;
    if (ev & (1 | 0x40)) h |= POLLIN;    // POLLIN, POLLRDNORM
    if (ev & 4) h |= POLLOUT;            // POLLOUT (= POLLWRNORM)
    return h;
}
int16_t revents_jeu(short h, int16_t ev) {
    int16_t r = 0;
    if (h & POLLIN) r |= (int16_t)(ev & (1 | 0x40));
    if (h & POLLOUT) r |= (int16_t)(ev & 4);
    if (h & POLLERR) r |= 8;
    if (h & POLLHUP) r |= 0x10;
    if (h & POLLNVAL) r |= 0x20;
    return r;
}

// ---------------------------------------------------------------- sfdnsres (résolution par l'hôte)
// Réponse sérialisée de GetAddrInfo (comme libnx et le module système) : par entrée, en gros-boutiste, u32 0xBEEFCAFE,
// flags, famille, type, protocole, longueur d'adresse, puis l'adresse (sockaddr_in : famille sur 16 bits gros-boutiste,
// port et adresse tels quels) et le nom canonique terminé par un zéro ; u32 0 à la fin.
void be32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 3; i >= 0; i--) v.push_back((uint8_t)(x >> (i * 8)));
}
std::string chaine_jeu(const Request::Buf& b) {
    if (!b.addr || !b.size) return "";
    const char* p = (const char*)b.addr;
    return std::string(p, strnlen(p, (size_t)b.size));
}
// résout (nœud, service) par l'hôte ; erreur getaddrinfo de FreeBSD (0 : succès), réponse sérialisée dans `out`
int32_t resoudre(const std::string& noeud, const std::string& service, int32_t type, std::vector<uint8_t>* out) {
    winsock();
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;   // IPv4 seulement : le reste du runtime ne parle qu'IPv4
    hints.ai_socktype = type == 2 ? SOCK_DGRAM : type == 1 ? SOCK_STREAM : 0;
    const int e = getaddrinfo(noeud.empty() ? nullptr : noeud.c_str(), service.empty() ? nullptr : service.c_str(),
                              &hints, &res);
    if (e || !res) {
        HLOG("bsd", "getaddrinfo(%s, %s) failed on the host (%d)", noeud.c_str(), service.c_str(), e);
        return 8;   // EAI_NONAME
    }
    int n = 0;
    for (addrinfo* a = res; a; a = a->ai_next) {
        if (a->ai_family != AF_INET || !a->ai_addr) continue;
        const sockaddr_in* s = (const sockaddr_in*)a->ai_addr;
        be32(*out, 0xBEEFCAFE);
        be32(*out, 0);   // flags
        be32(*out, 2);   // AF_INET
        be32(*out, a->ai_socktype == SOCK_DGRAM ? 2 : 1);
        be32(*out, a->ai_protocol == IPPROTO_UDP ? 17 : 6);
        be32(*out, 16);
        out->push_back(0);
        out->push_back(2);   // famille, 16 bits gros-boutiste
        // port et adresse : le SDK lit chacun comme un entier gros-boutiste et le range tel quel (petit-boutiste) dans le
        // sockaddr du jeu ; il faut donc leurs octets à l'envers de l'ordre réseau (127.0.0.1:8905 arrivait en
        // 1.0.0.127:51490 avec l'ordre réseau)
        const uint8_t* port = (const uint8_t*)&s->sin_port;
        const uint8_t* ip = (const uint8_t*)&s->sin_addr;
        out->push_back(port[1]);
        out->push_back(port[0]);
        for (int k = 3; k >= 0; k--) out->push_back(ip[k]);
        out->insert(out->end(), 8, 0);
        out->push_back(0);   // pas de nom canonique
        if (n++ == 0)
            HLOG("bsd", "getaddrinfo(%s) → %u.%u.%u.%u:%u (host)", noeud.c_str(), ip[0], ip[1], ip[2], ip[3],
                 (unsigned)((port[0] << 8) | port[1]));
    }
    freeaddrinfo(res);
    be32(*out, 0);
    return n ? 0 : 8;
}

// vrai : traitée ; faux : bouchon générique, comme avant ce service (hors ligne, ou commande non prise en charge)
bool handle_dns(Request& r) {
    // 6 GetAddrInfoRequest : A[0] nœud, A[1] service, A[2] indices, B[0] réponse → errno, erreur, taille
    // 12 GetAddrInfoRequestWithOptions : mêmes tampons (X ou A, B ou C) → taille, erreur, errno
    if ((r.cmd != 6 && r.cmd != 12) || !sortant()) return false;
    const std::string noeud = chaine_jeu(r.in_buf(0)), service = chaine_jeu(r.in_buf(1));
    int32_t type = 0;
    const auto hb = r.in_buf(2);   // indices sérialisés : type à l'octet 12, gros-boutiste
    if (hb.addr && hb.size >= 16) {
        const uint8_t* h = (const uint8_t*)hb.addr;
        type = (int32_t)((h[12] << 24) | (h[13] << 16) | (h[14] << 8) | h[15]);
    }
    std::vector<uint8_t> rep;
    const int32_t err = resoudre(noeud, service, type, &rep);
    const auto ob = r.out_buf(0);
    uint32_t taille = 0;
    if (!err && ob.addr) {
        if (rep.size() <= ob.size) {
            memcpy((void*)ob.addr, rep.data(), rep.size());
            taille = (uint32_t)rep.size();
        } else {
            HLOG("bsd", "getaddrinfo(%s): answer of %zu bytes, buffer of %llu", noeud.c_str(), rep.size(),
                 (unsigned long long)ob.size);
        }
    }
    const int32_t gai = err ? err : (taille ? 0 : 8);
    if (r.cmd == 6) {
        r.push<int32_t>(0);
        r.push<int32_t>(gai);
        r.push<uint32_t>(taille);
    } else {
        r.push<uint32_t>(taille);
        r.push<int32_t>(gai);
        r.push<int32_t>(0);
    }
    return true;
}

// ---------------------------------------------------------------- SendMMsg (30) / RecvMMsg (29)
// sendmsg / recvmsg du SDK passent par là, un message à la fois (nn::socket::detail::SendMsg : SendMMsg de 1). Le SDK
// sérialise les mmsghdr dans un tampon (nn::socket::detail, sdk 0x714018a640) : un octet 8, puis par message u32
// namelen, le nom, u32 iovlen, par morceau u64 longueur et les données, u32 controllen, le contrôle, u32 flags, u32
// msg_len. SendMMsg y met les données ; RecvMMsg n'y met que les longueurs (la place est réservée) et relit tout après
// l'appel (0x714018a8a0) : données, namelen, controllen, flags et msg_len, que le service écrit en place.
struct Morceau {
    uint8_t* donnees;
    uint64_t lg;
};
struct Message {
    uint8_t* nom = nullptr;
    uint32_t* namelen = nullptr;
    std::vector<Morceau> iov;
    uint32_t* controllen = nullptr;
    uint32_t* flags = nullptr;
    uint32_t* msg_len = nullptr;
};
// les messages du tampon ; faux s'il est mal formé
bool lire_messages(uint8_t* p, uint64_t taille, uint32_t n, std::vector<Message>* out) {
    uint64_t o = 1;   // l'octet 8 du début
    auto place = [&](uint64_t k) { return o + k <= taille; };
    for (uint32_t i = 0; i < n; i++) {
        Message m;
        if (!place(4)) return false;
        m.namelen = (uint32_t*)(p + o);
        o += 4;
        if (!place(*m.namelen)) return false;
        m.nom = p + o;
        o += *m.namelen;
        if (!place(4)) return false;
        uint32_t niov;
        memcpy(&niov, p + o, 4);
        o += 4;
        if (niov > 1024) return false;
        for (uint32_t k = 0; k < niov; k++) {
            if (!place(8)) return false;
            uint64_t lg;
            memcpy(&lg, p + o, 8);
            o += 8;
            if (!place(lg)) return false;
            m.iov.push_back({p + o, lg});
            o += lg;
        }
        if (!place(4)) return false;
        m.controllen = (uint32_t*)(p + o);
        o += 4;
        if (!place(*m.controllen)) return false;
        o += *m.controllen;
        if (!place(8)) return false;
        m.flags = (uint32_t*)(p + o);
        m.msg_len = (uint32_t*)(p + o + 4);
        o += 8;
        out->push_back(std::move(m));
    }
    return true;
}
// le tampon des messages : le premier descripteur non vide (son type ne change rien ici : même mémoire)
Request::Buf tampon_messages(const Request& r) {
    for (const auto* v : {&r.a, &r.x, &r.w, &r.b, &r.c})
        for (const auto& b : *v)
            if (b.addr && b.size) return b;
    return {};
}

// réception sur une socket de l'hôte, sans le verrou ; MSG_DONTWAIT (0x80) émulé sous Windows. -1 : errno dans *err
int recevoir_hote(HSock h, uint8_t* d, uint64_t lg, int32_t flags, bool tout_de_suite, sockaddr_in* de, int32_t* err) {
    int hf = (flags & 2) ? MSG_PEEK : 0;
#ifndef _WIN32
    if ((flags & 0x80) || tout_de_suite) hf |= MSG_DONTWAIT;
#else
    if ((flags & 0x80) || tout_de_suite) {
        WSAPOLLFD q{h, POLLIN, 0};
        if (WSAPoll(&q, 1, 0) <= 0) {
            *err = E_AGAIN;
            return -1;
        }
    }
#endif
    socklen_t sl = sizeof *de;
    const int n = de ? (int)recvfrom(h, (char*)d, (int)std::min<uint64_t>(lg, 0x7fffffff), hf, (sockaddr*)de, &sl)
                     : (int)recv(h, (char*)d, (int)std::min<uint64_t>(lg, 0x7fffffff), hf);
    if (n < 0) *err = errno_jeu(derniere_erreur());
    return n;
}

void send_mmsg(Request& r) {
    const int32_t fd = r.arg<int32_t>(0);
    const uint32_t vlen = r.arg<uint32_t>(4);
    const auto b = tampon_messages(r);
    std::vector<Message> ms;
    if (!b.addr || !lire_messages((uint8_t*)b.addr, b.size, vlen, &ms)) {
        HLOG("bsd", "SendMMsg fd %d: unreadable buffer (%u messages, %llu bytes)", fd, vlen, (unsigned long long)b.size);
        ret(r, -1, E_INVAL);
        return;
    }
    std::unique_lock<std::mutex> lk(g_lk);
    auto it = g_fds.find(fd);
    if (it == g_fds.end()) { ret(r, -1, E_BADF); return; }
    Fd& f = it->second;
    if (f.host == SANS && f.type == 2 && sortant()) hote_de(f);   // UDP vers l'extérieur, comme SendTo
    if (f.host == SANS && f.connected) {                          // boucle locale du jeu
        auto pit = g_fds.find(f.peer);
        if (pit == g_fds.end()) { ret(r, -1, E_PIPE); return; }
        for (Message& m : ms) {
            uint32_t n = 0;
            for (const Morceau& k : m.iov) {
                pit->second.rx.insert(pit->second.rx.end(), k.donnees, k.donnees + k.lg);
                n += (uint32_t)k.lg;
            }
            *m.msg_len = n;
        }
        g_cv.notify_all();
        ret(r, (int32_t)ms.size(), 0);
        return;
    }
    if (f.host == SANS) { ret(r, -1, E_NOTCONN); return; }
    const HSock h = f.host;
    lk.unlock();
    int32_t faits = 0;
    for (Message& m : ms) {
        uint64_t n = 0;
        int32_t err = 0;
        bool court = false;
        sockaddr_in vers{};
        const bool adresse = *m.namelen >= 8;
        if (adresse) {
            uint8_t a[16] = {};
            memcpy(a, m.nom, std::min<uint32_t>(*m.namelen, 16));
            vers = vers_hote(a);
        }
        for (const Morceau& k : m.iov) {
            if (!k.lg) continue;
            const int e = adresse ? (int)sendto(h, (const char*)k.donnees, (int)k.lg, 0, (const sockaddr*)&vers, sizeof vers)
                                  : (int)send(h, (const char*)k.donnees, (int)k.lg, 0);
            if (e < 0) {
                err = errno_jeu(derniere_erreur());
                break;
            }
            n += (uint64_t)e;
            if ((uint64_t)e < k.lg) {   // envoi partiel (socket non bloquante pleine) : le reste au prochain appel
                court = true;
                break;
            }
        }
        if (err && !n) {
            if (!faits) { ret(r, -1, err); return; }
            break;
        }
        *m.msg_len = (uint32_t)n;
        faits++;
        if (court || err) break;
    }
    ret(r, faits, 0);
}

void recv_mmsg(Request& r) {
    const int32_t fd = r.arg<int32_t>(0);
    const uint32_t vlen = r.arg<uint32_t>(4);
    const int32_t flags = r.arg<int32_t>(8);
    const auto b = tampon_messages(r);
    std::vector<Message> ms;
    if (!b.addr || !lire_messages((uint8_t*)b.addr, b.size, vlen, &ms)) {
        HLOG("bsd", "RecvMMsg fd %d: unreadable buffer (%u messages, %llu bytes)", fd, vlen, (unsigned long long)b.size);
        ret(r, -1, E_INVAL);
        return;
    }
    std::unique_lock<std::mutex> lk(g_lk);
    auto it = g_fds.find(fd);
    if (it == g_fds.end()) { ret(r, -1, E_BADF); return; }
    Fd& f = it->second;
    auto fin = [](Message& m, uint32_t n, uint32_t namelen) {   // ni contrôle ni drapeaux en retour
        *m.namelen = namelen;
        *m.controllen = 0;
        *m.flags = 0;
        *m.msg_len = n;
    };
    if (f.host == SANS) {
        if (!f.connected) { ret(r, -1, E_NOTCONN); return; }
        if (f.rx.empty()) { ret(r, f.peer_closed ? 0 : -1, f.peer_closed ? 0 : E_AGAIN); return; }
        int32_t faits = 0;
        for (Message& m : ms) {
            if (f.rx.empty()) break;
            uint32_t n = 0;
            for (const Morceau& k : m.iov) {
                const size_t c = std::min<size_t>(f.rx.size(), (size_t)k.lg);
                std::copy(f.rx.begin(), f.rx.begin() + c, k.donnees);
                f.rx.erase(f.rx.begin(), f.rx.begin() + c);
                n += (uint32_t)c;
            }
            fin(m, n, 0);
            faits++;
        }
        ret(r, faits, 0);
        return;
    }
    const HSock h = f.host;
    const bool udp = f.type == 2;
    lk.unlock();
    int32_t faits = 0;
    for (Message& m : ms) {
        uint64_t n = 0;
        int32_t err = 0;
        sockaddr_in de{};
        bool vide = false;
        for (size_t k = 0; k < m.iov.size(); k++) {
            if (!m.iov[k].lg) continue;
            // le premier morceau attend comme la socket (bloquante ou non) ; les suivants prennent ce qui est arrivé
            const bool tout_de_suite = faits > 0 || n > 0;
            const int e = recevoir_hote(h, m.iov[k].donnees, m.iov[k].lg, flags, tout_de_suite, udp ? &de : nullptr, &err);
            if (e < 0) break;
            if (e == 0) { vide = true; break; }   // fin du flux
            n += (uint64_t)e;
            if (udp || (uint64_t)e < m.iov[k].lg) break;   // un datagramme par message ; un flux : ce qui était là
        }
        if (err && !n) {
            if (n == 0 && err == E_AGAIN && faits) break;
            if (!faits) { ret(r, -1, err); return; }
            break;
        }
        uint32_t namelen = 0;
        if (udp && *m.namelen >= 16) {
            uint8_t a[16];
            vers_jeu(de, a);
            memcpy(m.nom, a, 16);
            namelen = 16;
        }
        fin(m, (uint32_t)n, namelen);
        faits++;
        if (vide || !udp) break;   // un flux : un seul message par appel
    }
    ret(r, faits, 0);
}

// ---------------------------------------------------------------- commandes
void handle(Request& r) {
    static std::set<uint32_t> seen;
    {
        std::lock_guard<std::mutex> lk(g_lk);
        if (seen.insert(r.cmd).second) HLOG("bsd", "command %u (input %zu bytes)", r.cmd, r.in_size);
    }
    int32_t a0 = r.arg<int32_t>(0), a1 = r.arg<int32_t>(4), a2 = r.arg<int32_t>(8);
    switch (r.cmd) {
    case 0: case 36: ret(r, 0, 0); return;       // RegisterClient / initialisation
    case 1: return;                              // StartMonitoring
    case 2: case 3: {                            // Socket / SocketExempt(domaine, type, proto)
        std::lock_guard<std::mutex> lk(g_lk);
        if (a0 == AF_INET6_JEU && sortant()) {   // le réseau réel est IPv4 : gRPC essaie IPv6 d'abord, puis IPv4
            static bool dit = false;
            if (!dit) HLOG("bsd", "IPv6 socket refused (the real network is IPv4): the caller falls back to IPv4");
            dit = true;
            ret(r, -1, E_AFNOSUPPORT);
            return;
        }
        int32_t fd = g_next++;
        Fd f;
        f.type = (a1 & 0xff) == 2 ? 2 : 1;       // (SOCK_NONBLOCK / SOCK_CLOEXEC éventuels dans les bits hauts)
        f.nonblock = (a1 & (0x20000000 | O_NONBLOCK_JEU)) != 0;   // SOCK_NONBLOCK : FreeBSD, Linux
        g_fds[fd] = std::move(f);
        ret(r, fd, 0);
        return;
    }
    case 31: {                                   // EventFd(initval u64, flags)
        std::lock_guard<std::mutex> lk(g_lk);
        int32_t fd = g_next++;
        Fd f;
        f.eventfd = true;
        f.counter = r.arg<uint64_t>(0);
        f.semaphore = (r.arg<int32_t>(8) & 1) != 0;
        g_fds[fd] = std::move(f);
        ret(r, fd, 0);
        return;
    }
    case 4: ret(r, -1, E_NOENT); return;         // Open
    case 6: {                                    // Poll(nfds, timeout ms) A : pollfd[] → B
        int32_t nfds = a0, timeout = a1;
        auto in = r.in_buf();
        auto out = r.out_buf();
        std::vector<PollFd> p(nfds > 0 ? nfds : 0);
        if (nfds > 0 && in.addr) memcpy(p.data(), (void*)in.addr, std::min<uint64_t>(in.size, p.size() * 8));
        std::unique_lock<std::mutex> lk(g_lk);
        // sockets de l'hôte parmi les surveillées (réseau réel) : interrogées sans le verrou
        std::vector<HPoll> hp;
        std::vector<size_t> hi;
        auto count = [&] {
            int n = 0;
            hp.clear();
            hi.clear();
            for (size_t i = 0; i < p.size(); i++) {
                auto& q = p[i];
                auto it = g_fds.find(q.fd);
                if (it != g_fds.end() && it->second.host != SANS) {
                    HPoll h{};
                    h.fd = it->second.host;
                    h.events = evenements_hote(q.events);
                    hp.push_back(h);
                    hi.push_back(i);
                    q.revents = 0;
                    continue;
                }
                q.revents = it == g_fds.end() ? (q.fd >= 0 ? 0x20 : 0) : ready(it->second, q.events);   // POLLNVAL
                if (q.revents) n++;
            }
            return n;
        };
        auto hotes = [&](int ms) {   // verrou rendu pendant l'attente de l'hôte
            if (hp.empty()) return 0;
            lk.unlock();
            const int rc = hote_poll(hp.data(), hp.size(), ms);
            lk.lock();
            int n = 0;
            if (rc > 0)
                for (size_t k = 0; k < hp.size(); k++)
                    if ((p[hi[k]].revents = revents_jeu(hp[k].revents, p[hi[k]].events))) n++;
            return n;
        };
        int n = count();
        n += hotes(0);
        if (!n && timeout != 0) {
            auto dl = std::chrono::steady_clock::now() +
                      std::chrono::milliseconds(timeout < 0 ? 1000 : std::min(timeout, 1000));
            if (hp.empty()) {
                while (!(n = count()) && hp.empty() && g_cv.wait_until(lk, dl) != std::cv_status::timeout) {}
            }
            // des sockets de l'hôte : attente par tranches de 5 ms (un eventfd du jeu peut aussi se réveiller)
            while (!n && !hp.empty() && std::chrono::steady_clock::now() < dl) {
                n = hotes(5);
                if (!n) n = count() + hotes(0);
            }
        }
        if (out.addr) memcpy((void*)out.addr, p.data(), std::min<uint64_t>(out.size, p.size() * 8));
        ret(r, n, 0);
        return;
    }
    case 5: {                                    // Select : rien de prêt après un court délai
        ret(r, 0, 0);
        return;
    }
    case 8: case 9: case 25: {                   // Recv / RecvFrom / Read(fd) → B (RecvFrom : B[1] adresse)
        std::unique_lock<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it == g_fds.end()) { ret(r, -1, E_BADF); return; }
        Fd& f = it->second;
        if (f.host != SANS) {
            const HSock h = f.host;
            const int32_t flags = r.cmd == 25 ? 0 : a1;
            lk.unlock();
            auto b = r.out_buf(0);
            int hf = (flags & 2) ? MSG_PEEK : 0;
#ifndef _WIN32
            if (flags & 0x80) hf |= MSG_DONTWAIT;
#else
            if (flags & 0x80) {   // MSG_DONTWAIT (absent de Winsock) : rien à lire tout de suite → EAGAIN
                WSAPOLLFD q{h, POLLIN, 0};
                if (WSAPoll(&q, 1, 0) <= 0) { ret(r, -1, E_AGAIN); if (r.cmd == 9) r.push<uint32_t>(0); return; }
            }
#endif
            sockaddr_in de{};
            socklen_t lg = sizeof de;
            const int n = r.cmd == 9 ? (int)recvfrom(h, (char*)b.addr, (int)b.size, hf, (sockaddr*)&de, &lg)
                                     : (int)recv(h, (char*)b.addr, (int)b.size, hf);
            if (n < 0) { ret(r, -1, errno_jeu(derniere_erreur())); if (r.cmd == 9) r.push<uint32_t>(0); return; }
            ret(r, n, 0);
            if (r.cmd == 9) {
                auto ab = r.out_buf(1);
                uint8_t a[16];
                vers_jeu(de, a);
                if (ab.addr && ab.size >= 16) memcpy((void*)ab.addr, a, 16);
                r.push<uint32_t>(ab.addr ? 16 : 0);
            }
            return;
        }
        if (f.eventfd) {
            if (!f.counter) { ret(r, -1, E_AGAIN); return; }
            uint64_t v = f.semaphore ? 1 : f.counter;
            f.counter -= v;
            auto b = r.out_buf();
            if (b.addr && b.size >= 8) memcpy((void*)b.addr, &v, 8);
            ret(r, 8, 0);
            return;
        }
        if (f.connected) {
            if (f.rx.empty()) { ret(r, f.peer_closed ? 0 : -1, f.peer_closed ? 0 : E_AGAIN); return; }
            auto b = r.out_buf();
            size_t n = std::min<size_t>(f.rx.size(), (size_t)b.size);
            for (size_t i = 0; i < n; i++) ((uint8_t*)b.addr)[i] = f.rx[i];
            f.rx.erase(f.rx.begin(), f.rx.begin() + n);
            ret(r, (int32_t)n, 0);
            return;
        }
        ret(r, -1, E_NOTCONN);
        return;
    }
    case 10: case 11: case 24: {                 // Send / SendTo / Write(fd) + A (SendTo : A[1] adresse)
        std::unique_lock<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it == g_fds.end()) { ret(r, -1, E_BADF); return; }
        Fd& f = it->second;
        // UDP vers l'extérieur avec le réseau réel : la socket de l'hôte naît au premier envoi
        if (f.host == SANS && r.cmd == 11 && f.type == 2 && sortant()) hote_de(f);
        if (f.host != SANS) {
            const HSock h = f.host;
            lk.unlock();
            auto b = r.in_buf(0);
            int n;
            auto ab = r.in_buf(1);
            if (r.cmd == 11 && ab.addr && ab.size >= 8) {
                uint8_t a[16] = {};
                memcpy(a, (void*)ab.addr, std::min<uint64_t>(ab.size, 16));
                const sockaddr_in s = vers_hote(a);
                n = (int)sendto(h, (const char*)b.addr, (int)b.size, 0, (const sockaddr*)&s, sizeof s);
            } else {
                n = (int)send(h, (const char*)b.addr, (int)b.size, 0);
            }
            if (n < 0) { ret(r, -1, errno_jeu(derniere_erreur())); return; }
            ret(r, n, 0);
            return;
        }
        if (f.eventfd) {
            auto b = r.in_buf();
            uint64_t v = 0;
            if (b.addr && b.size >= 8) memcpy(&v, (void*)b.addr, 8);
            f.counter += v;
            g_cv.notify_all();
            ret(r, 8, 0);
            return;
        }
        if (f.connected) {
            auto pit = g_fds.find(f.peer);
            if (pit == g_fds.end()) { ret(r, -1, E_PIPE); return; }
            auto b = r.in_buf();
            const uint8_t* d = (const uint8_t*)b.addr;
            pit->second.rx.insert(pit->second.rx.end(), d, d + b.size);
            g_cv.notify_all();
            ret(r, (int32_t)b.size, 0);
            return;
        }
        ret(r, -1, r.cmd == 11 ? E_NETUNREACH : E_NOTCONN);
        return;
    }
    case 12: {                                   // Accept(fd) → B : adresse du pair
        std::lock_guard<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it == g_fds.end() || !it->second.listening) { ret(r, -1, E_BADF); return; }
        if (it->second.accept_q.empty()) { ret(r, -1, E_AGAIN); return; }
        int32_t fd = it->second.accept_q.front();
        it->second.accept_q.pop_front();
        auto b = r.out_buf();
        if (b.addr && b.size >= 16) {
            uint8_t a[16] = {16, 2, 0, 0, 127, 0, 0, 1};
            memcpy((void*)b.addr, a, 16);
        }
        ret(r, fd, 0);
        r.push<uint32_t>(16);
        return;
    }
    case 13: {                                   // Bind(fd) + A sockaddr
        std::lock_guard<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it == g_fds.end()) { ret(r, -1, E_BADF); return; }
        Fd& f = it->second;
        auto b = r.in_buf();
        memset(f.addr, 0, 16);
        if (b.addr) memcpy(f.addr, (void*)b.addr, std::min<uint64_t>(b.size, 16));
        f.addr[0] = 16;
        f.addr[1] = 2;
        if (f.type == 2 && sortant()) {          // UDP, réseau réel : liée sur l'hôte (port choisi par l'hôte)
            const HSock h = hote_de(f);
            if (h == SANS) { ret(r, -1, E_NOBUFS); return; }
            sockaddr_in s = vers_hote(f.addr);
            if (bind(h, (const sockaddr*)&s, sizeof s) != 0) { ret(r, -1, errno_jeu(derniere_erreur())); return; }
            socklen_t lg = sizeof s;
            getsockname(h, (sockaddr*)&s, &lg);
            vers_jeu(s, f.addr);
            f.bound = true;
            HLOG("bsd", "bind fd %d UDP port %u (host)", a0, port_of(f.addr));
            ret(r, 0, 0);
            return;
        }
        if (!port_of(f.addr)) {                  // port éphémère
            uint16_t p = g_port++;
            f.addr[2] = (uint8_t)(p >> 8);
            f.addr[3] = (uint8_t)p;
        }
        f.bound = true;
        HLOG("bsd", "bind fd %d port %u", a0, port_of(f.addr));
        ret(r, 0, 0);
        return;
    }
    case 18: {                                   // Listen
        std::lock_guard<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it == g_fds.end()) { ret(r, -1, E_BADF); return; }
        it->second.listening = true;
        ret(r, 0, 0);
        return;
    }
    case 14: {                                   // Connect(fd) + A sockaddr
        std::unique_lock<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it == g_fds.end()) { ret(r, -1, E_BADF); return; }
        uint8_t a[16] = {};
        auto b = r.in_buf();
        if (b.addr) memcpy(a, (void*)b.addr, std::min<uint64_t>(b.size, 16));
        bool local = (a[4] == 127) || (!a[4] && !a[5] && !a[6] && !a[7]);
        int32_t lst = -1;
        if (local && it->second.type != 2)
            for (auto& [k, f] : g_fds)
                if (f.listening && port_of(f.addr) == port_of(a)) lst = k;
        if (lst < 0 && sortant()) {              // réseau réel : vers l'hôte (un serveur local hors du jeu compris)
            Fd& f = it->second;
            const HSock h = hote_de(f);
            if (h == SANS) { ret(r, -1, E_NOBUFS); return; }
            lk.unlock();
            const sockaddr_in s = vers_hote(a);
            const int rc = connect(h, (const sockaddr*)&s, sizeof s);
            int32_t e = rc ? errno_jeu(derniere_erreur()) : 0;
#ifdef _WIN32
            if (e == E_AGAIN) e = E_INPROGRESS;  // Winsock : WSAEWOULDBLOCK pour une connexion non bloquante
#endif
            HLOG("bsd", "connect fd %d to %u.%u.%u.%u:%u → host network%s", a0, a[4], a[5], a[6], a[7], port_of(a),
                 rc && e != E_INPROGRESS ? " (failed)" : "");
            ret(r, rc ? -1 : 0, e);
            return;
        }
        HLOG("bsd", "connect fd %d to %u.%u.%u.%u:%u → %s", a0, a[4], a[5], a[6], a[7], port_of(a),
             lst >= 0 ? "loopback" : "unreachable");
        if (lst < 0) {                           // hors boucle locale : réseau injoignable
            it->second.failed_connect = true;
            g_cv.notify_all();
            ret(r, -1, E_NETUNREACH);
            return;
        }
        int32_t srv = g_next++;
        Fd& sf = g_fds[srv];
        sf.connected = true;
        sf.peer = a0;
        memcpy(sf.addr, g_fds[lst].addr, 16);
        Fd& cf = g_fds[a0];
        cf.connected = true;
        cf.peer = srv;
        if (!cf.bound) {
            uint16_t p = g_port++;
            uint8_t ca[16] = {16, 2, (uint8_t)(p >> 8), (uint8_t)p, 127, 0, 0, 1};
            memcpy(cf.addr, ca, 16);
            cf.bound = true;
        }
        g_fds[lst].accept_q.push_back(srv);
        g_cv.notify_all();
        ret(r, 0, 0);
        return;
    }
    case 15: {                                   // GetPeerName → B
        std::lock_guard<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it != g_fds.end() && it->second.host != SANS) {
            sockaddr_in s{};
            socklen_t lg = sizeof s;
            if (getpeername(it->second.host, (sockaddr*)&s, &lg) != 0) { ret(r, -1, errno_jeu(derniere_erreur())); r.push<uint32_t>(0); return; }
            auto b = r.out_buf();
            uint8_t a[16];
            vers_jeu(s, a);
            if (b.addr && b.size >= 16) memcpy((void*)b.addr, a, 16);
            ret(r, 0, 0);
            r.push<uint32_t>(16);
            return;
        }
        ret(r, -1, E_NOTCONN);
        return;
    }
    case 16: case 17: {                          // GetSockName / GetSockOpt → B (zéros ; SO_ERROR = 0)
        auto b = r.out_buf();
        if (b.addr) memset((void*)b.addr, 0, b.size);
        std::lock_guard<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        const HSock h = it != g_fds.end() ? it->second.host : SANS;
        if (r.cmd == 16) {                       // GetSockName : adresse liée
            if (h != SANS) {
                sockaddr_in s{};
                socklen_t lg = sizeof s;
                if (getsockname(h, (sockaddr*)&s, &lg) == 0 && b.addr && b.size >= 16) {
                    uint8_t a[16];
                    vers_jeu(s, a);
                    memcpy((void*)b.addr, a, 16);
                }
            } else if (it != g_fds.end() && b.addr && b.size >= 16) {
                memcpy((void*)b.addr, it->second.addr, 16);
            }
        }
        const bool so_error = (a1 == 0xffff && a2 == 0x1007) || (a1 == 1 && a2 == 4);   // FreeBSD, Linux
        if (r.cmd == 17 && !so_error && it != g_fds.end()) {
            // une option donnée par SetSockOpt est relue telle quelle (gRPC relit TCP_NODELAY pour vérifier, avant que
            // la socket de l'hôte existe) ; la socket de l'hôte, si elle existe, donne sa valeur
            int32_t v = 0;
            bool connue = false;
            for (auto& [k, val] : it->second.opts)
                if (k.first == a1 && k.second == a2) v = val, connue = true;
            int hn, ho;
            if (h != SANS && option_hote(a1, a2, &hn, &ho)) {
                int hv = 0;
                socklen_t lg = sizeof hv;
                if (getsockopt(h, hn, ho, (char*)&hv, &lg) == 0) {
                    v = (ho == TCP_NODELAY || ho == SO_REUSEADDR || ho == SO_KEEPALIVE || ho == SO_BROADCAST) ? (hv != 0) : hv;
                    connue = true;
                }
            }
            if (connue && b.addr && b.size >= 4) {
                memcpy((void*)b.addr, &v, 4);
                ret(r, 0, 0);
                r.push<uint32_t>(4);
                return;
            }
        }
        if (r.cmd == 17 && so_error) {   // SO_ERROR : erreur de connexion différée
            int32_t e = it != g_fds.end() && it->second.failed_connect ? E_NETUNREACH : 0;
            if (h != SANS) {
                int he = 0;
                socklen_t lg = sizeof he;
                getsockopt(h, SOL_SOCKET, SO_ERROR, (char*)&he, &lg);
                e = he ? errno_jeu(he) : 0;
            }
            if (b.addr && b.size >= 4) memcpy((void*)b.addr, &e, 4);
        }
        ret(r, 0, 0);
        r.push<uint32_t>((uint32_t)b.size);
        return;
    }
    case 21: {                                   // SetSockOpt(fd, niveau, nom) + A valeur
        std::lock_guard<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it == g_fds.end()) { ret(r, -1, E_BADF); return; }
        auto b = r.in_buf();
        int32_t v = 0;
        if (b.addr && b.size >= 4) memcpy(&v, (void*)b.addr, 4);
        it->second.opts.push_back({{a1, a2}, v});
        if (it->second.host != SANS) appliquer_option(it->second.host, a1, a2, v);
        ret(r, 0, 0);
        return;
    }
    case 19: {                                   // Ioctl(fd, requête) : FIONBIO
        std::lock_guard<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it != g_fds.end() && (uint32_t)a1 == 0x8004667eu) {
            auto b = r.in_buf();
            int32_t v = 0;
            if (b.addr && b.size >= 4) memcpy(&v, (void*)b.addr, 4);
            it->second.nonblock = v != 0;
            if (it->second.host != SANS) mode_non_bloquant(it->second.host, v != 0);
        }
        ret(r, 0, 0);
        return;
    }
    case 20: {                                   // Fcntl(fd, commande, argument) : F_GETFL 3, F_SETFL 4, O_NONBLOCK 4
        std::lock_guard<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it == g_fds.end()) { ret(r, 0, 0); return; }
        static bool dit = false;
        if (!dit && a1 == 4) HLOG("bsd", "fcntl fd %d F_SETFL %#x", a0, (unsigned)a2);
        dit = dit || a1 == 4;
        if (a1 == 3) {   // F_GETFL : les drapeaux donnés, O_NONBLOCK selon l'état (FIONBIO, SOCK_NONBLOCK compris)
            const int32_t fl = it->second.fl & ~(O_NONBLOCK_JEU | 4);
            ret(r, fl | (it->second.nonblock ? (it->second.fl & 4 ? 4 : O_NONBLOCK_JEU) : 0), 0);
            return;
        }
        if (a1 == 4) {
            it->second.fl = a2;
            it->second.nonblock = (a2 & (O_NONBLOCK_JEU | 4)) != 0;   // le jeu passe 0x800 (Linux, libnx) ; 4 : FreeBSD
            if (it->second.host != SANS) mode_non_bloquant(it->second.host, it->second.nonblock);
        }
        ret(r, 0, 0);
        return;
    }
    case 22: {                                   // Shutdown(fd, how)
        std::lock_guard<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it != g_fds.end() && it->second.host != SANS) shutdown(it->second.host, a1);
        ret(r, 0, 0);
        return;
    }
    case 23: ret(r, 0, 0); return;               // ShutdownAllSockets
    case 29: case 30: {                          // RecvMMsg / SendMMsg(fd, vlen, flags[, délai]) + tampon des messages
        static bool dit = false;
        if (!dit)
            HLOG("bsd", "%s: input %zu bytes, buffers A %zu X %zu B %zu C %zu W %zu", r.cmd == 30 ? "SendMMsg" : "RecvMMsg",
                 r.in_size, r.a.size(), r.x.size(), r.b.size(), r.c.size(), r.w.size());
        dit = true;
        if (r.cmd == 30) send_mmsg(r);
        else recv_mmsg(r);
        return;
    }
    case 7: ret(r, -1, E_NOTSUP); return;        // Sysctl
    case 26: {                                   // Close
        std::lock_guard<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it == g_fds.end()) { ret(r, -1, E_BADF); return; }
        auto pit = g_fds.find(it->second.peer);
        if (it->second.connected && pit != g_fds.end()) pit->second.peer_closed = true;
        if (it->second.host != SANS) fermer(it->second.host);
        g_fds.erase(it);
        g_cv.notify_all();
        ret(r, 0, 0);
        return;
    }
    case 27: {                                   // DuplicateSocket
        std::lock_guard<std::mutex> lk(g_lk);
        auto it = g_fds.find(a0);
        if (it == g_fds.end()) { ret(r, -1, E_BADF); return; }
        if (it->second.host != SANS) { ret(r, -1, E_NOTSUP); return; }   // une socket de l'hôte n'a qu'un propriétaire
        int32_t fd = g_next++;
        g_fds[fd] = it->second;
        ret(r, fd, 0);
        return;
    }
    }
    ret(r, -1, E_NOTSUP);
}

struct Registrar {
    Registrar() {
        for (const char* n : {"bsd:u", "bsd:s", "bsd:a"})
            register_service(n, [n] { return svc(n, [](Request& r) { handle(r); return true; }); });
        register_service("sfdnsres", [] { return svc("sfdnsres", [](Request& r) { return handle_dns(r); }); });
    }
} g_reg;

}  // namespace

uint32_t reseau_adresse_ipv4() {
    // socket UDP « connectée » vers une adresse publique : aucun paquet ne part, l'hôte choisit l'interface de sortie
    winsock();
    uint32_t ip = htonl(0x7f000001);
    HSock h = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (h == SANS) return ip;
    sockaddr_in s{};
    s.sin_family = AF_INET;
    s.sin_port = htons(53);
    s.sin_addr.s_addr = htonl(0x08080808);
    if (connect(h, (const sockaddr*)&s, sizeof s) == 0) {
        socklen_t lg = sizeof s;
        if (getsockname(h, (sockaddr*)&s, &lg) == 0 && s.sin_addr.s_addr) ip = s.sin_addr.s_addr;
    }
    fermer(h);
    return ip;
}

}  // namespace hos
