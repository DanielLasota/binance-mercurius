#include <arpa/inet.h>
#include <ares.h>
#include <fcntl.h>
#include <linux/errqueue.h>
#include <linux/ethtool.h>
#include <linux/fs.h>
#include <linux/net_tstamp.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <numeric>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>
#include <nlohmann/json.hpp>

using namespace std;
using namespace chrono_literals;
using json = nlohmann::json;
using ns = int64_t;
using Samples = vector<ns>;

void check(bool ok, string_view error) {
    if (!ok) throw runtime_error(string(error));
}

void sys(int result, const char* what) {
    if (result < 0) throw system_error(errno, generic_category(), what);
}

struct Fd {
    int fd = -1;
    Fd() = default;
    Fd(const Fd&) = delete;
    ~Fd() { if (fd >= 0) close(fd); }
};

struct Endpoint {
    string host, authority, path, stream;
};

Endpoint parse_url(string url) {
    bool ws = url.starts_with("wss://");
    check(ws || url.starts_with("https://"), "expected wss:// or https://");
    url.erase(0, ws ? 6 : 8);
    auto slash = url.find('/');
    check(slash != string::npos && url.find_first_of(" \t\r\n#") == string::npos, "invalid URL");
    Endpoint e;
    e.authority = url.substr(0, slash);
    e.host = e.authority.substr(0, e.authority.find(':'));
    check(!e.host.empty() && e.host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") == string::npos
          && (e.authority == e.host || e.authority == e.host + ":443"), "invalid host or port");
    if (ws) e.stream = (e.host == "dstream.binance.com" ? "btcusd_perp" : "btcusdt") + string("@bookTicker");
    e.path = url.substr(slash) + (ws ? e.stream : "ping");
    return e;
}

void dns_check(int status) {
    check(status == ARES_SUCCESS, ares_strerror(status));
}

struct Answer {
    set<string> ips;
    int ttl = INT_MAX;
};

Answer lookup(const string& host, const char* server, int queries = 1) {
    ares_options opt{};
    char dns[] = "b"; // Ignore /etc/hosts, including our own previous winner.
    opt.lookups = dns;
    opt.timeout = 2000;
    opt.tries = 1;
    ares_channel ch{};
    dns_check(ares_init_options(&ch, &opt, ARES_OPT_EVENT_THREAD | ARES_OPT_LOOKUPS |
                                ARES_OPT_QUERY_CACHE | ARES_OPT_TIMEOUTMS | ARES_OPT_TRIES));
    unique_ptr<ares_channeldata, decltype(&ares_destroy)> guard(ch, ares_destroy);
    dns_check(ares_set_servers_csv(ch, server));
    ares_addrinfo_hints hints{};
    hints.ai_family = AF_INET;
    hints.ai_flags = ARES_AI_NOSORT;
    Answer answer;
    for (int i = 0; i < queries; ++i) {
        ares_getaddrinfo(ch, host.c_str(), nullptr, &hints,
            [](void* arg, int status, int, ares_addrinfo* result) {
                if (status) cerr << "DNS: " << ares_strerror(status) << '\n';
                if (!result) return;
                auto& a = *static_cast<Answer*>(arg);
                for (auto c = result->cnames; c; c = c->next) a.ttl = min(a.ttl, c->ttl);
                for (auto n = result->nodes; n; n = n->ai_next) {
                    char ip[INET_ADDRSTRLEN];
                    auto addr = reinterpret_cast<sockaddr_in*>(n->ai_addr);
                    if (n->ai_family == AF_INET && inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof ip)) {
                        a.ips.insert(ip);
                        a.ttl = min(a.ttl, n->ai_ttl);
                    }
                }
                ares_freeaddrinfo(result);
            }, &answer);
        dns_check(ares_queue_wait_empty(ch, -1));
    }
    return answer;
}

struct Observation {
    time_t first_seen = 0, last_seen = 0;
    uint64_t seen_count = 0;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Observation, first_seen, last_seen, seen_count)
using History = map<string, Observation>;

set<string> recent_ips(const History& history, time_t now) {
    set<string> ips;
    for (auto& [ip, obs] : history) {
        in_addr addr{};
        check(inet_pton(AF_INET, ip.c_str(), &addr) == 1, "invalid IPv4 in DNS cache");
        if (obs.last_seen >= now - 86400 && obs.last_seen <= now) ips.insert(ip);
    }
    return ips;
}

void save_history(const string& path, const History& history) {
    string tmp = path + "." + to_string(getpid()) + ".tmp";
    ofstream file(tmp, ios::noreplace);
    file << json(history).dump(2) << '\n';
    file.close();
    check(file.good(), "cannot write " + tmp);
    sys(rename(tmp.c_str(), path.c_str()), "rename DNS cache");
}

set<string> discover(const string& host, int seconds, bool use_cache) {
    set<string> ips;
    if (!seconds && !use_cache) {
        for (auto server : {"1.1.1.1", "8.8.8.8"}) {
            cout << "DNS " << server << " x3\n" << flush;
            ips.merge(lookup(host, server, 3).ips);
        }
        return ips;
    }

    string path = ".mercurius-" + host + ".json";
    History history;
    if (ifstream file(path); file) history = json::parse(file).get<History>();
    else check(!use_cache && errno == ENOENT, "cannot read " + path);
    if (use_cache) {
        ips = recent_ips(history, time(nullptr));
        check(!ips.empty(), "no IPs seen in the last 24h in " + path);
        return ips;
    }

    using Clock = chrono::steady_clock;
    const auto start = Clock::now(), end = start + chrono::seconds(seconds);
    struct Resolver {
        const char* ip;
        Clock::time_point next{};
        int quiet = 0;
    };
    Resolver servers[] = {{"1.1.1.1"}, {"8.8.8.8"}, {"9.9.9.9"}, {"208.67.222.222"}, {"169.254.169.253"}};
    for (;;) {
        auto& server = *ranges::min_element(servers, {}, &Resolver::next);
        if (server.next >= end) break;
        this_thread::sleep_until(server.next);
        if (Clock::now() >= end) break;
        auto answer = lookup(host, server.ip);
        server.next = Clock::now() + chrono::seconds(answer.ips.empty() ? 5 : max(1, answer.ttl));
        if (answer.ips.empty()) continue;
        auto before = ips.size();
        auto now = time(nullptr);
        for (auto& ip : answer.ips) {
            ips.insert(ip);
            auto& obs = history[ip];
            if (!obs.seen_count) obs.first_seen = now;
            obs.last_seen = now;
            ++obs.seen_count;
        }
        save_history(path, history);
        cout << chrono::duration_cast<chrono::seconds>(Clock::now() - start).count()
             << "s  " << server.ip << "  unique=" << ips.size() << "  new=" << ips.size() - before
             << "  history=" << history.size() << '\n' << flush;
        if (ips.size() != before) {
            for (auto& s : servers) s.quiet = 0;
        } else ++server.quiet;
        if (ranges::all_of(servers, [](auto& s) { return s.quiet >= 3; })) {
            cout << "DNS: 3 replies per resolver without new IPs\n";
            return ips;
        }
    }
    cout << "DNS: no more queries within time budget\n";
    return ips;
}

ns now(clockid_t clock = CLOCK_MONOTONIC) {
    timespec t{};
    sys(clock_gettime(clock, &t), "clock_gettime");
    return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
}

struct Source {
    string mode = "app", device;
    Fd phc;
    clockid_t clock = CLOCK_MONOTONIC;
};

void setup(Source& src) {
    if (src.mode == "kernel") src.clock = CLOCK_REALTIME;
    if (src.mode != "nic") {
        check(src.device.empty() && (src.mode == "kernel" || src.mode == "app"),
              "use --timestamp app|kernel or --timestamp nic --interface IFACE");
        return;
    }
    ifreq req{};
    check(!src.device.empty() && src.device.size() < IFNAMSIZ, "nic requires --interface IFACE");
    strcpy(req.ifr_name, src.device.c_str());
    Fd sock;
    sys(sock.fd = socket(AF_INET, SOCK_DGRAM, 0), "socket");
    ethtool_ts_info info{};
    info.cmd = ETHTOOL_GET_TS_INFO;
    req.ifr_data = reinterpret_cast<char*>(&info);
    sys(ioctl(sock.fd, SIOCETHTOOL, &req), "ETHTOOL_GET_TS_INFO");
    check(info.phc_index >= 0 && (info.so_timestamping & SOF_TIMESTAMPING_RX_HARDWARE),
          "no RX hardware timestamping or PHC");
    string path = "/dev/ptp" + to_string(info.phc_index);
    sys(src.phc.fd = open(path.c_str(), O_RDONLY), path.c_str());
    src.clock = static_cast<clockid_t>((~unsigned(src.phc.fd) << 3) | 3);
    now(src.clock);
}

struct Disconnect : runtime_error { using runtime_error::runtime_error; };

struct Connection {
    Fd socket;
    unique_ptr<SSL, decltype(&SSL_free)> ssl{nullptr, SSL_free};
    ns stamp = 0;
    string buffer;
};

// Feed exactly one TLS record. Read its final byte separately so an earlier
// timestamp cannot stand in for a missing timestamp on the last TCP segment.
void record(Connection& c, const Source& src) {
    array<unsigned char, 5 + 18432> bytes;
    auto read_exact = [&](size_t offset, size_t count, bool last) {
        while (count) {
            iovec io{bytes.data() + offset, count};
            alignas(cmsghdr) char control[512];
            msghdr msg{};
            msg.msg_iov = &io;
            msg.msg_iovlen = 1;
            msg.msg_control = control;
            msg.msg_controllen = sizeof control;
            auto n = recvmsg(c.socket.fd, &msg, 0);
            if (n == 0 || (n < 0 && errno == ECONNRESET)) throw Disconnect("TCP closed");
            sys(n, "recvmsg");
            offset += n;
            count -= n;
            if (!last || src.mode == "app") continue;
            check(!(msg.msg_flags & MSG_CTRUNC), "truncated control data");
            c.stamp = 0;
            for (auto h = CMSG_FIRSTHDR(&msg); h; h = CMSG_NXTHDR(&msg, h)) {
                if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_TIMESTAMPING ||
                    h->cmsg_len < CMSG_LEN(sizeof(scm_timestamping))) continue;
                scm_timestamping ts;
                memcpy(&ts, CMSG_DATA(h), sizeof ts);
                auto t = ts.ts[src.mode == "nic" ? 2 : 0];
                c.stamp = t.tv_sec * 1'000'000'000LL + t.tv_nsec;
            }
            if (!c.stamp) throw runtime_error("missing " + src.mode + " RX timestamp");
        }
    };
    read_exact(0, 5, false);
    size_t len = bytes[3] * 256u + bytes[4];
    check(len > 0 && len <= bytes.size() - 5, "invalid TLS record");
    read_exact(5, len - 1, false);
    read_exact(4 + len, 1, true);
    check(BIO_write(SSL_get_rbio(c.ssl.get()), bytes.data(), 5 + len) == int(5 + len), "BIO_write");
}

void receive(Connection& c, const Source& src) {
    char data[16384];
    for (;;) {
        int n = SSL_read(c.ssl.get(), data, sizeof data);
        if (n > 0) {
            if (src.mode == "app") c.stamp = now();
            c.buffer.append(data, n);
            check(c.buffer.size() <= 65536, "oversized message");
            return;
        }
        int error = SSL_get_error(c.ssl.get(), n);
        if (error == SSL_ERROR_ZERO_RETURN) throw Disconnect("TLS closed");
        check(error == SSL_ERROR_WANT_READ, "SSL_read failed");
        record(c, src);
    }
}

void send_tls(Connection& c, const string& data) {
    if (SSL_write(c.ssl.get(), data.data(), data.size()) != int(data.size()))
        throw Disconnect("SSL_write failed");
}


string base64(const unsigned char* data, int size) {
    string out(4 * ((size + 2) / 3), '\0');
    EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), data, size);
    return out;
}

string control_frame(int opcode, string_view payload) {
    unsigned char mask[4];
    check(RAND_bytes(mask, 4) == 1, "RAND_bytes");
    string frame{char(0x80 | opcode), char(0x80 | payload.size())};
    frame.append(reinterpret_cast<char*>(mask), 4);
    for (size_t i = 0; i < payload.size(); ++i) frame += char(payload[i] ^ mask[i % 4]);
    return frame;
}

// Drain all complete frames before reading another record. A fragmented
// message inherits the stamp of the record containing its final fragment.
struct Frame {
    int opcode;
    bool fin;
    string data;
};

bool next_frame(string& b, Frame& f) {
    if (b.size() < 2) return false;
    f.fin = b[0] & 128;
    f.opcode = b[0] & 15;
    size_t n = uint8_t(b[1]), header = 2;
    check(!(b[0] & 112) && n < 127 && (f.opcode < 8 || (f.fin && n < 126)), "bad WS frame");
    if (n == 126) {
        if (b.size() < 4) return false;
        n = uint8_t(b[2]) * 256u + uint8_t(b[3]);
        header = 4;
    }
    if (b.size() < header + n) return false;
    f.data = b.substr(header, n);
    b.erase(0, header + n);
    return true;
}

struct Result {
    string ip;
    Samples tcp, connect, tls, rtt, lag;
    unordered_map<uint64_t, ns> events;
    int errors = 0, drops = 0;
};

ns elapsed(ns start, ns end) {
    check(end >= start, "negative RTT: check clock and timestamp source");
    return end - start;
}

void websocket(Connection& c, const Source& src, const Endpoint& e, Result& r) {
    string ping = "mercurius";
    auto frame = control_frame(9, ping);
    ns deadline = now() + 2'000'000'000;
    ns start = now(src.clock);
    send_tls(c, frame);
    ns pong = -1;
    string text;
    bool fragmented = false;
    Frame f{};
    do {
        if (!next_frame(c.buffer, f)) {
            receive(c, src);
            continue;
        }
        if (f.opcode == 8) throw Disconnect("WS close");
        if (f.opcode == 9) send_tls(c, control_frame(10, f.data));
        else if (f.opcode == 10) {
            if (pong == -1 && f.data == ping) pong = elapsed(start, c.stamp);
        } else {
            check(f.opcode == (fragmented ? 0 : 1), "unexpected WS opcode");
            text += f.data;
            check(text.size() <= 65536, "oversized WS message");
            fragmented = !f.fin;
            if (fragmented) continue;
            auto msg = json::parse(text);
            check(msg.at("stream") == e.stream, "unexpected stream");
            auto& id = msg.at("data").at("u");
            check(id.is_number_unsigned(), "invalid update ID");
            r.events.try_emplace(id.get<uint64_t>(), c.stamp);
            text.clear();
        }
    } while (now() < deadline + (pong < 0 ? 3'000'000'000LL : 0));
    check(pong >= 0, "missing WS pong");
    check(!r.events.empty(), "no bookTicker events");
    send_tls(c, control_frame(8, ""));
    r.rtt.push_back(pong);
}

void request(Connection& c, const Endpoint& e, const Source& src, Result& r) {
    bool ws = !e.stream.empty();
    string req = "GET " + e.path + " HTTP/1.1\r\nHost: " + e.authority + "\r\n";
    string accept;
    if (ws) {
        unsigned char nonce[16], digest[SHA_DIGEST_LENGTH];
        check(RAND_bytes(nonce, 16) == 1, "RAND_bytes");
        string key = base64(nonce, 16);
        req += "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
               "Sec-WebSocket-Key: " + key + "\r\n";
        key += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        SHA1(reinterpret_cast<const unsigned char*>(key.data()), key.size(), digest);
        accept = base64(digest, sizeof digest);
    } else req += "Connection: close\r\n";
    req += "\r\n";
    ns start = now(src.clock);
    send_tls(c, req);
    size_t end;
    while ((end = c.buffer.find("\r\n\r\n")) == string::npos) receive(c, src);
    string header = c.buffer.substr(0, end + 2);
    c.buffer.erase(0, end + 4);
    check(header.starts_with(ws ? "HTTP/1.1 101 " : "HTTP/1.1 200 "), header.substr(0, header.find('\r')));
    if (ws) {
        bool valid = false;
        istringstream lines(header);
        for (string line; getline(lines, line);) {
            if (strncasecmp(line.c_str(), "Sec-WebSocket-Accept:", 21) != 0) continue;
            istringstream value(line.substr(21));
            string token;
            value >> token;
            valid = token == accept;
        }
        check(valid, "invalid WS accept");
        websocket(c, src, e, r);
    } else {
        // Binance /ping has a fixed JSON body, including with chunked transfer.
        transform(header.begin(), header.end(), header.begin(), [](unsigned char ch) { return tolower(ch); });
        bool chunked = header.contains("\r\ntransfer-encoding: chunked\r\n");
        string expected = chunked ? "2\r\n{}\r\n0\r\n\r\n" : "{}";
        while (c.buffer.size() < expected.size()) receive(c, src);
        check(c.buffer == expected, "invalid /ping response");
        r.rtt.push_back(elapsed(start, c.stamp));
    }
}

void probe(SSL_CTX* ctx, const Endpoint& e, const Source& src, Result& r) {
    Connection c;
    int fd = c.socket.fd = socket(AF_INET, SOCK_STREAM, 0);
    sys(fd, "socket");
    timeval timeout{5, 0};
    for (int opt : {SO_SNDTIMEO, SO_RCVTIMEO})
        sys(setsockopt(fd, SOL_SOCKET, opt, &timeout, sizeof timeout), "socket timeout");
    int one = 1;
    sys(setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one), "TCP_NODELAY");
    if (src.mode != "app") {
        int flags = SOF_TIMESTAMPING_SOFTWARE | SOF_TIMESTAMPING_RX_SOFTWARE;
        if (src.mode == "nic") {
            sys(setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, src.device.c_str(), src.device.size()+1),
                "SO_BINDTODEVICE");
            flags = SOF_TIMESTAMPING_RAW_HARDWARE | SOF_TIMESTAMPING_RX_HARDWARE;
        }
        sys(setsockopt(fd, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof flags), "SO_TIMESTAMPING");
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(443);
    check(inet_pton(AF_INET, r.ip.c_str(), &addr.sin_addr) == 1, "invalid IPv4");
    ns start = now();
    sys(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr), "connect");
    r.connect.push_back(now() - start);
    c.ssl.reset(SSL_new(ctx));
    SSL* ssl = c.ssl.get();
    check(ssl && SSL_set_fd(ssl, fd) && SSL_set_tlsext_host_name(ssl, e.host.c_str()) &&
          SSL_set1_host(ssl, e.host.c_str()), "TLS setup");
    start = now();
    check(SSL_connect(ssl) == 1, "TLS handshake or certificate verification failed");
    r.tls.push_back(now() - start);
    tcp_info info{};
    socklen_t len = sizeof info;
    sys(getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &len), "TCP_INFO");
    r.tcp.push_back(ns(info.tcpi_rtt) * 1000);

    // SSL_connect uses the socket with read-ahead off. Keep the write BIO.
    BIO* input = BIO_new(BIO_s_mem());
    check(input, "BIO_new");
    SSL_set0_rbio(ssl, input);
    request(c, e, src, r);
}

void compare_events(vector<Result>& rows) {
    vector<Result*> live;
    for (auto& r : rows)
        if (!r.events.empty()) live.push_back(&r);
    if (live.size() < 2) return;
    for (auto [id, first] : live.front()->events) {
        bool common = true;
        for (auto r : live) {
            auto it = r->events.find(id);
            if (it == r->events.end()) { common = false; break; }
            first = min(first, it->second);
        }
        if (common)
            for (auto r : live) r->lag.push_back(r->events.at(id) - first);
    }
}

ns percentile(const Samples& sorted, size_t p) {
    return sorted.at((sorted.size() * p - 1) / 100);
}

double jitter(const Samples& s) {
    double mean = accumulate(s.begin(), s.end(), 0.0) / s.size();
    double sum = 0;
    for (double x : s) sum += (x - mean) * (x - mean);
    return sqrt(sum / s.size());
}

void print_stats(const char* label, const Samples& s) {
    if (s.empty()) return;
    printf("  %-12s %6zu %11.3f %11.3f %11.3f %11.3f %11.3f %11.3f\n",
           label, s.size(), s.front()/1e3, percentile(s,50)/1e3, percentile(s,95)/1e3,
           percentile(s,99)/1e3, s.back()/1e3, jitter(s)/1e3);
}

string rank_ips(vector<Result>& rows, bool ws) {
    bool race = ws && rows.size() > 1;
    for (auto& r : rows)
        for (auto s : {&r.tcp, &r.connect, &r.tls, &r.rtt, &r.lag}) ranges::sort(*s);
    auto score = [race](const Result& r) {
        auto& s = race ? r.lag : r.rtt;
        return tuple{s.empty(), r.errors + r.drops, s.empty() ? 0 : percentile(s, 50),
                     s.empty() ? 0 : percentile(s, 95), r.rtt.empty() ? 0 : percentile(r.rtt, 50)};
    };
    ranges::stable_sort(rows, {}, score);
    printf("\n  %-12s %6s %11s %11s %11s %11s %11s %11s\n",
           "metric [us]", "n", "min", "p50", "p95", "p99", "max", "jitter");
    for (auto& r : rows) {
        printf("%s  errors=%d  disconnects=%d\n", r.ip.c_str(), r.errors, r.drops);
        print_stats("TCP_INFO", r.tcp);
        print_stats("connect", r.connect);
        print_stats("TLS", r.tls);
        print_stats(ws ? "WS ping" : "REST RTT", r.rtt);
        print_stats("WS lag", r.lag);
    }
    auto& best = rows.front();
    check(!get<0>(score(best)), race ? "no common events" : "no successful samples");
    return best.ip;
}

string updated_hosts(const string& data, const string& host, const string& ip) {
    const string entry = ip + " " + host + " # BINANCE-EDGE\n";
    istringstream input(data);
    string output;
    bool replaced = false;
    for (string line; getline(input, line);) {
        auto hash = line.find('#');
        istringstream fields(line.substr(0, hash));
        string address, name;
        fields >> address;
        bool found = false;
        int names = 0;
        while (fields >> name) {
            ++names;
            if (strcasecmp(name.c_str(), host.c_str()) == 0) found = true;
        }
        if (found && names == 1 && hash != string::npos &&
            line.substr(hash, line.find_last_not_of(" \t\r") - hash + 1) == "# BINANCE-EDGE") {
            if (!replaced) output += entry;
            replaced = true;
        } else {
            if (found) cerr << "Warning: keeping unmanaged mapping for " << host << '\n';
            output += line;
            if (!input.eof()) output += '\n';
        }
    }
    if (!replaced) {
        if (!output.empty() && output.back() != '\n') output += '\n';
        output += entry;
    }
    return output;
}

string read_hosts(const char* path, struct stat& st) {
    Fd file;
    sys(file.fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK), path);
    sys(fstat(file.fd, &st), path);
    check(S_ISREG(st.st_mode), "expected a regular hosts file");
    string data;
    char buf[8192];
    while (auto n = read(file.fd, buf, sizeof buf)) {
        sys(n, path);
        data.append(buf, n);
    }
    return data;
}

void save_hosts(int dir, const char* dest, const string& data, const struct stat& st, unsigned flags) {
    char path[] = "/etc/hosts.XXXXXX";
    Fd file;
    sys(file.fd = mkstemp(path), "mkstemp");
    try {
        for (size_t pos = 0; pos < data.size();) {
            auto n = write(file.fd, data.data() + pos, data.size() - pos);
            sys(n, "write hosts");
            check(n > 0, "short write");
            pos += n;
        }
        sys(fchown(file.fd, st.st_uid, st.st_gid), "fchown");
        sys(fchmod(file.fd, st.st_mode & 07777), "fchmod");
        sys(fsync(file.fd), "fsync");
        sys(syscall(SYS_renameat2, dir, path, dir, dest, flags), dest);
    } catch (...) {
        unlink(path);
        throw;
    }
    sys(fsync(dir), "fsync /etc");
}

void change_hosts(const string& host = {}, const string& ip = {}) {
    constexpr auto hosts = "/etc/hosts", backup = "/etc/hosts.bak";
    Fd dir;
    sys(dir.fd = open("/etc", O_DIRECTORY | O_RDONLY), "/etc");
    sys(flock(dir.fd, LOCK_EX), "lock /etc");
    struct stat st{}, bak{};
    if (host.empty()) {
        auto data = read_hosts(backup, bak);
        if (lstat(hosts, &st) < 0) {
            if (errno != ENOENT) sys(-1, hosts);
            save_hosts(dir.fd, hosts, data, bak, RENAME_NOREPLACE);
        } else {
            check(S_ISREG(st.st_mode), "expected a regular /etc/hosts");
            save_hosts(dir.fd, hosts, data, st, 0);
        }
        return;
    }
    auto original = read_hosts(hosts, st);
    auto data = updated_hosts(original, host, ip);
    if (lstat(backup, &bak) == 0) {
        check(S_ISREG(bak.st_mode), "expected a regular /etc/hosts.bak");
    } else {
        if (errno != ENOENT) sys(-1, backup);
        save_hosts(dir.fd, backup, original, st, RENAME_NOREPLACE);
    }
    if (data != original) save_hosts(dir.fd, hosts, data, st, 0);
}

void self_test() {
    History history{{"192.0.2.1", {1, 3600, 2}}, {"192.0.2.2", {1, 3599, 1}}};
    check(recent_ips(json(history).get<History>(), 90000) == set<string>{"192.0.2.1"}, "DNS cache age");
    Samples s{1, 2, 3, 4};
    check(percentile(s, 50) == 2 && percentile(s, 99) == 4 && jitter(s) == sqrt(1.25), "stats");
    vector<Result> rows(2);
    rows[0].events = {{1, 100}, {2, 120}, {3, 200}};
    rows[1].events = {{1, 107}, {2, 119}};
    compare_events(rows);
    ranges::sort(rows[0].lag);
    ranges::sort(rows[1].lag);
    check(rows[0].lag == Samples{0, 1} && rows[1].lag == Samples{0, 7}, "event comparison");
    Frame f{};
    string data = "\x81\x03" "ab";
    check(!next_frame(data, f), "partial frame");
    data += "c\x89\x01x";
    check(next_frame(data, f) && f.data == "abc" && next_frame(data, f) && f.opcode == 9 &&
          f.data == "x" && data.empty(), "coalesced frames");
    string hosts = "127.0.0.1 localhost\r\n1.2.3.4 other.test # BINANCE-EDGE\n";
    string entry = "1.1.1.1 api.test # BINANCE-EDGE\n";
    check(updated_hosts(hosts, "api.test", "1.1.1.1") == hosts + entry, "add host");
    check(updated_hosts(hosts + entry + entry + "# end", "api.test", "2.2.2.2") ==
          hosts + "2.2.2.2 api.test # BINANCE-EDGE\n# end", "replace only own entries");
    cout << "OK\n";
}

int main(int argc, char** argv) try {
    signal(SIGPIPE, SIG_IGN);
    if (argc == 2 && string_view(argv[1]) == "--restore-host") {
        change_hosts();
        cout << "Restored /etc/hosts from /etc/hosts.bak\n";
        return 0;
    }
    Source src;
    string endpoint;
    int rounds = 0, seconds = 0;
    bool write = false, only = false, use_cache = false;
    for (int i = 1; i < argc; ++i) {
        string arg = argv[i];
        if (arg == "--self-test") { self_test(); return 0; }
        if (arg == "--help") {
            cout << "mercurius --endpoint NAME [--rounds N] [--timestamp app|kernel|nic] "
                    "[--interface IFACE] [--write-host] [--discover-secs N | --use-cache]\n"
                    "mercurius --endpoint NAME --discover-only [--discover-secs N]\n"
                    "mercurius --restore-host\n";
            return 0;
        }
        if (arg == "--write-host") { write = true; continue; }
        if (arg == "--discover-only") { only = true; continue; }
        if (arg == "--use-cache") { use_cache = true; continue; }
        check(++i < argc, "missing value for " + arg);
        if (arg == "--endpoint") endpoint = argv[i];
        else if (arg == "--timestamp") src.mode = argv[i];
        else if (arg == "--interface") src.device = argv[i];
        else if (arg == "--rounds" || arg == "--discover-secs") {
            size_t used;
            int value = stoi(argv[i], &used);
            check(used == strlen(argv[i]) && value > 0, "invalid " + arg);
            if (arg == "--rounds") rounds = value;
            else seconds = value;
        } else throw runtime_error("unknown option: " + arg);
    }
    check(!only || !write, "--discover-only cannot write /etc/hosts");
    check(!use_cache || (!only && !seconds), "--use-cache conflicts with discovery");
    if (only && !seconds) seconds = 300;
    if (!rounds) rounds = seconds || use_cache ? 1 : 5;
    ifstream config("config.json");
    check(config.good(), "cannot open config.json");
    auto urls = json::parse(config);
    check(urls.contains(endpoint), "select --endpoint from config.json: " + urls.dump(2));
    string url = urls.at(endpoint);
    Endpoint e = parse_url(url);
    if (!only) setup(src);
    cout << (use_cache ? "Cache " : "DNS ") << e.host << '\n';
    dns_check(ares_library_init(ARES_LIB_INIT_ALL));
    auto ips = discover(e.host, seconds, use_cache);
    ares_library_cleanup();
    check(!ips.empty(), "no DNS A records");
    cout << ips.size() << " unique IPv4 addresses\n";
    for (auto& ip : ips) cout << "  " << ip << '\n';
    if (only) return 0;
    if (e.host == "stream.binance.com" && (seconds || use_cache))
        check(ips.size() * rounds <= 300, "Spot WS: over 300 connection attempts, reduce rounds or IPs");
    vector<Result> rows;
    for (auto& ip : ips) rows.emplace_back().ip = ip;
    cout << url + (e.stream.empty() ? "ping" : e.stream) << "  timestamp=" << src.mode
         << "  rounds=" << rounds << '\n';
    unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    check(ctx && SSL_CTX_set_default_verify_paths(ctx.get()), "TLS trust store");
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
    for (int i = 0; i < rounds; ++i) {
        cout << "Round " << i + 1 << "/" << rounds << '\n' << flush;
        vector<jthread> workers;
        for (auto& r : rows) workers.emplace_back([&] {
            r.events.clear();
            try {
                probe(ctx.get(), e, src, r);
            } catch (const exception& ex) {
                r.events.clear();
                if (dynamic_cast<const Disconnect*>(&ex)) ++r.drops;
                else ++r.errors;
                cerr << r.ip + ": " + ex.what() + "\n";
            }
        });
        workers.clear();
        compare_events(rows);
        if (i + 1 < rounds) this_thread::sleep_for(250ms);
    }
    string winner = rank_ips(rows, !e.stream.empty());
    cout << "Winner: " << winner << "  " << e.host << '\n';
    if (write) {
        change_hosts(e.host, winner);
        cout << "Updated /etc/hosts\n";
    }
} catch (const exception& ex) {
    cerr << "Error: " << ex.what() << '\n';
    return 1;
}
