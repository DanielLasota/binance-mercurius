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

#include "Pairs.hpp"
#include <simdjson.h>
#include <atomic>
#include <deque>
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
#include <random>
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
    string host, authority, path;
    bool ws = false, depth = false, spot = false;
    bool use_event_time() const { return spot && depth; }
    unordered_map<string_view, size_t> symbols;
    vector<string> streams;
};

Endpoint parse_url(string url, const Market* market = nullptr, bool depth = false) {
    Endpoint e;
    e.ws = url.starts_with("wss://");
    check(e.ws || url.starts_with("https://"), "expected wss:// or https://");
    check(e.ws == (market != nullptr), "unsupported endpoint or protocol");
    url.erase(0, e.ws ? 6 : 8);
    auto slash = url.find('/');
    check(slash != string::npos && url.find_first_of(" \t\r\n#") == string::npos, "invalid URL");
    e.authority = url.substr(0, slash);
    e.host = e.authority.substr(0, e.authority.find(':'));
    check(!e.host.empty() && e.host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") == string::npos
          && (e.authority == e.host || e.authority == e.host + ":443"), "invalid host or port");
    e.path = url.substr(slash);
    if (!market) {
        e.path += "ping";
        return e;
    }
    e.depth = depth;
    for (auto symbol : market->pairs) {
        string stream(symbol);
        for (char& ch : stream) ch = char(tolower(static_cast<unsigned char>(ch)));
        stream += depth ? "@depth@100ms" : "@trade";
        if (!e.streams.empty()) e.path += '/';
        e.path += stream;
        e.symbols.emplace(symbol, e.streams.size());
        e.streams.push_back(move(stream));
    }
    e.spot = market->endpoint == "spot-ws";
    if (e.spot) e.path += "&timeUnit=microsecond";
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
    bool t_diff = false;
    Fd phc;
    clockid_t clock = CLOCK_MONOTONIC;
};

void setup(Source& src) {
    if (src.mode == "kernel" || (src.mode == "app" && src.t_diff)) src.clock = CLOCK_REALTIME;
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
            if (src.mode == "app") c.stamp = now(src.clock);
            c.buffer.append(data, n);
            check(c.buffer.size() <= (4u << 20) + sizeof data + 10, "oversized message");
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
    string_view data;
};

constexpr size_t max_message = 4u << 20;

bool next_frame(string_view& b, Frame& f) {
    if (b.size() < 2) return false;
    f.fin = b[0] & 128;
    f.opcode = b[0] & 15;
    size_t n = uint8_t(b[1]), header = 2;
    check(!(b[0] & 112) && n < 128 && (f.opcode < 8 || (f.fin && n < 126)), "bad WS frame");
    if (n >= 126) {
        header += n == 126 ? 2 : 8;
        if (b.size() < header) return false;
        n = 0;
        for (size_t i = 2; i < header; ++i) {
            n = n * 256 + uint8_t(b[i]);
            check(n <= max_message, "oversized WS frame");
        }
    }
    if (b.size() < header + n) return false;
    f.data = b.substr(header, n);
    b.remove_prefix(header + n);
    return true;
}

struct Key {
    size_t symbol;
    uint64_t first, last;
    auto operator<=>(const Key&) const = default;
};

struct Event {
    Key key;
    ns stamp;
};

struct Result {
    string ip;
    Samples tcp, connect, tls, rtt, lag;
    vector<Samples> by_symbol;
    vector<Event> events;
    set<size_t> active;
    size_t received = 0, total = 0, messages = 0, bytes = 0;
    int errors = 0, drops = 0, wins = 0;

    double coverage() const { return total ? 100.0 * received / total : 0; }

};

// The last handshake (or failure) schedules a shared window. Early readers
// keep draining TLS during setup so their socket buffers do not fill up.
constexpr ns second_ns = 1'000'000'000;
struct Window {
    atomic<size_t> pending;
    int seconds;
    atomic<ns> start{0};
    void ready() {
        if (--pending == 0) start = now() + second_ns;
    }
};

Event parse_event(simdjson::ondemand::parser& parser, string& text, const Endpoint& e, ns rx, bool t_diff) {
    if (text.capacity() < text.size() + simdjson::SIMDJSON_PADDING)
        text.reserve(text.size() + simdjson::SIMDJSON_PADDING);
    auto doc = parser.iterate(text).value();
    auto stream = doc["stream"].get_string().value();
    auto data = doc["data"].get_object().value();
    auto symbol = e.symbols.at(data["s"].get_string().value());
    check(stream == e.streams[symbol], "unexpected stream");
    if (t_diff) {
        auto timestamp = data[e.use_event_time() ? "E" : "T"].get_int64().value();
        ns scale = e.spot ? 1'000 : 1'000'000;
        check(timestamp > 0 && timestamp <= INT64_MAX / scale && rx >= 0, "invalid WS timestamp");
        return {{symbol, 0, 0}, rx - timestamp * scale};
    }
    if (!e.depth) return {{symbol, 0, data["t"].get_uint64().value()}, rx};
    auto first = data["U"].get_uint64().value();
    return {{symbol, first, data["u"].get_uint64().value()}, rx};
}

ns elapsed(ns start, ns end) {
    check(end >= start, "negative RTT: check clock and timestamp source");
    return end - start;
}

void websocket(Connection& c, const Source& src, const Endpoint& e, Result& r, Window*& window) {
    string ping = "mercurius";
    auto frame = control_frame(9, ping);
    simdjson::ondemand::parser parser;
    r.events.reserve(65536);
    ns start = now(src.clock);
    send_tls(c, frame);
    window->ready();
    auto& shared = *window;
    window = nullptr;
    ns pong = -1;
    string text;
    bool fragmented = false;
    Frame f{};
    string_view unread = c.buffer;
    ns begin = 0;
    size_t bytes = 0;
    for (;;) {
        if (!begin) begin = shared.start.load();
        ns t = now();
        if (begin && t >= begin + shared.seconds * second_ns) break;
        if (!next_frame(unread, f)) {
            c.buffer.erase(0, c.buffer.size() - unread.size());
            receive(c, src);
            unread = c.buffer;
            continue;
        }
        if (f.opcode == 8) throw Disconnect("WS close");
        if (f.opcode == 9) send_tls(c, control_frame(10, f.data));
        else if (f.opcode == 10) {
            if (pong == -1 && f.data == ping) pong = elapsed(start, c.stamp);
        } else {
            check(f.opcode == (fragmented ? 0 : 1), "unexpected WS opcode");
            check(text.size() + f.data.size() <= max_message, "oversized WS message");
            text += f.data;
            fragmented = !f.fin;
            if (fragmented) continue;
            auto event = parse_event(parser, text, e, c.stamp, src.t_diff);
            if (begin && t >= begin) {
                r.events.push_back(event);
                bytes += text.size();
            }
            text.clear();
        }
    }
    check(pong >= 0, "missing WS pong");
    check(!r.events.empty(), "no WS events");
    send_tls(c, control_frame(8, ""));
    r.bytes += bytes;
    r.messages += r.events.size();
    r.rtt.push_back(pong);
}

void request(Connection& c, const Endpoint& e, const Source& src, Result& r, Window*& window) {
    bool ws = e.ws;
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
    while ((end = c.buffer.find("\r\n\r\n")) == string::npos) {
        check(c.buffer.size() <= 65536, "oversized HTTP header");
        receive(c, src);
    }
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
        websocket(c, src, e, r, window);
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

void probe(SSL_CTX* ctx, const Endpoint& e, const Source& src, Result& r, Window*& window) {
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
    request(c, e, src, r, window);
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

double win_rate(const Samples& sorted) {
    auto wins = upper_bound(sorted.begin(), sorted.end(), 0) - sorted.begin();
    return sorted.empty() ? 0 : 100.0 * wins / sorted.size();
}

auto ws_score(const Samples& lag, int faults, double coverage, ns ping, bool t_diff = false) {
    return tuple{lag.empty(), faults, -lround(coverage * 10),
                 lag.empty() ? 0 : percentile(lag, 50), lag.empty() ? 0 : percentile(lag, 95),
                 lag.empty() ? 0 : percentile(lag, 99), t_diff ? 0.0 : -win_rate(lag), ping};
}

size_t relative_samples(vector<Result*>& live, vector<Samples>& round) {
    vector<size_t> pos(live.size());
    size_t total = 0;
    for (;;) {
        const Key* key = nullptr;
        for (size_t i = 0; i < live.size(); ++i) {
            const auto& events = live[i]->events;
            if (pos[i] < events.size() && (!key || events[pos[i]].key < *key))
                key = &events[pos[i]].key;
        }
        if (!key) break;
        ++total;
        ns first = INT64_MAX;
        size_t count = 0;
        for (size_t i = 0; i < live.size(); ++i) {
            const auto& events = live[i]->events;
            if (pos[i] < events.size() && events[pos[i]].key == *key) {
                first = min(first, events[pos[i]++].stamp);
                ++count;
            }
        }
        if (count != live.size() || count < 2) continue;
        for (size_t i = 0; i < live.size(); ++i) {
            auto& r = *live[i];
            ns lag = r.events[pos[i]-1].stamp - first;
            round[i].push_back(lag);
            r.by_symbol[key->symbol].push_back(lag);
        }
    }
    for (auto r : live) r->total += total;
    return total;
}

void compare_events(vector<Result>& rows, bool t_diff = false) {
    vector<Result*> live;
    for (auto& r : rows) {
        if (r.events.empty()) continue;
        live.push_back(&r);
        for (auto& event : r.events) r.active.insert(event.key.symbol);
        if (t_diff) continue;
        ranges::sort(r.events, [](const Event& a, const Event& b) {
            return tie(a.key, a.stamp) < tie(b.key, b.stamp);
        });
        auto duplicates = ranges::unique(r.events, {}, &Event::key);
        r.events.erase(duplicates.begin(), duplicates.end());
        r.received += r.events.size();
    }
    if (live.empty()) return;
    vector<Samples> round(live.size());
    size_t total = 0;
    if (t_diff) {
        for (size_t i = 0; i < live.size(); ++i) {
            auto& r = *live[i];
            for (auto& event : r.events) {
                round[i].push_back(event.stamp);
                r.by_symbol[event.key.symbol].push_back(event.stamp);
            }
        }
    } else {
        total = relative_samples(live, round);
        if (live.size() == 1) {
            if (rows.size() == 1) ++live.front()->wins;
            return;
        }
    }
    if (round.front().empty()) return;
    for (size_t i = 0; i < live.size(); ++i) {
        auto& lag = round[i];
        ranges::sort(lag);
        live[i]->lag.insert(live[i]->lag.end(), lag.begin(), lag.end());
    }
    auto score = [&](size_t i) {
        return ws_score(round[i], 0, t_diff ? 0 : 100.0 * live[i]->events.size() / total, live[i]->rtt.back(), t_diff);
    };
    size_t best = 0;
    for (size_t i = 1; i < live.size(); ++i)
        if (score(i) < score(best)) best = i;
    for (size_t i = 0; i < live.size(); ++i)
        if (score(i) == score(best)) ++live[i]->wins;
}

void print_stream_stats(Result& r, int measure_seconds, bool t_diff) {
    double seconds = measure_seconds * double(r.rtt.size());
    if (!seconds) return;
    printf("  %.1f msg/s  %.3f MiB/s  symbols=%zu/%zu",
           r.messages / seconds, r.bytes / seconds / 1048576, r.active.size(), r.by_symbol.size());
    if (!t_diff) printf("  coverage=%.3f%%", r.coverage());
    printf("  rounds won=%d", r.wins);
    if (r.lag.empty()) {
        puts("  win=n/a");
        return;
    }
    if (!t_diff) printf("  win=%.3f%%", win_rate(r.lag));
    putchar('\n');
    double p50 = 0, p95 = 0, p99 = 0;
    size_t n = 0;
    for (auto& samples : r.by_symbol) {
        if (samples.empty()) continue;
        ranges::sort(samples);
        ++n;
        p50 += percentile(samples, 50);
        p95 += percentile(samples, 95);
        p99 += percentile(samples, 99);
    }
    printf("  Symbol-weighted [us] n=%zu  p50=%.3f  p95=%.3f  p99=%.3f\n",
           n, p50/n/1e3, p95/n/1e3, p99/n/1e3);
}

void rank_ips(vector<Result>& rows, const Endpoint& e, int seconds, bool t_diff) {
    bool ws = e.ws;
    bool race = ws && (t_diff || rows.size() > 1);
    for (auto& r : rows)
        for (auto s : {&r.tcp, &r.connect, &r.tls, &r.rtt, &r.lag}) ranges::sort(*s);
    if (race) {
        ranges::stable_sort(rows, {}, [t_diff](const Result& r) {
            return ws_score(r.lag, r.errors + r.drops, r.coverage(),
                            r.rtt.empty() ? INT64_MAX : percentile(r.rtt, 50), t_diff);
        });
    } else {
        ranges::stable_sort(rows, {}, [](const Result& r) {
            return tuple{r.rtt.empty(), r.errors + r.drops, r.rtt.empty() ? 0 : percentile(r.rtt, 50),
                         r.rtt.empty() ? 0 : percentile(r.rtt, 95)};
        });
    }
    printf("\n  %-12s %6s %11s %11s %11s %11s %11s %11s\n",
           "metric [us]", "n", "min", "p50", "p95", "p99", "max", "jitter");
    for (auto& r : rows) {
        printf("%s  errors=%d  disconnects=%d\n", r.ip.c_str(), r.errors, r.drops);
        print_stats("TCP_INFO", r.tcp);
        print_stats("connect", r.connect);
        print_stats("TLS", r.tls);
        print_stats(ws ? "WS ping" : "REST RTT", r.rtt);
        print_stats(t_diff ? (e.use_event_time() ? "RX - E" : "RX - T") : "WS lag", r.lag);
        if (ws) print_stream_stats(r, seconds, t_diff);
    }
}

// Only results from the current group are comparable.
vector<string> qualifiers(const vector<Result>& rows, size_t places, bool final) {
    vector<string> passed;
    for (const auto& r : rows) {
        if (r.rtt.empty()) continue;
        if (final && rows.size() > 1 && r.lag.empty()) continue;
        passed.push_back(r.ip);
    }
    if (passed.size() > places) {
        check(!rows[places - 1].lag.empty(), "no common events to decide qualification");
        passed.resize(places);
    }
    return passed;
}

struct Stage {
    size_t groups;
    int seconds, rounds;
};

Stage stage_for(size_t count, int final_rounds) {
    if (count <= 4) return {1, 15, final_rounds};
    size_t groups = (count + 3) / 4;
    if (count > 40) return {groups, 3, 1};
    if (count > 16) return {groups, 5, 1};
    if (count > 8) return {groups, 10, 1};
    return {groups, 10, 2};
}

// Spread the remainder across groups, e.g. 9 -> 3+3+3 instead of 4+4+1.
size_t group_size(size_t remaining, size_t groups) {
    return (remaining + groups - 1) / groups;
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
    ifstream config("config.json");
    auto urls = json::parse(config);
    size_t sizes[] = {49, 49, 20};
    for (auto& m : markets) {
        for (bool depth : {false, true}) {
            auto e = parse_url(urls.at(string(m.endpoint)), &m, depth);
            check(e.symbols.size() == sizes[&m - markets] && e.streams.size() == e.symbols.size(), "pairs");
            check(e.path.starts_with("/stream?streams=") &&
                  e.path.ends_with("&timeUnit=microsecond") == (m.endpoint == "spot-ws") &&
                  ranges::count(e.path, '/') == int(m.pairs.size()), "combined URL");
            simdjson::ondemand::parser parser;
            for (size_t i = 0; i < e.streams.size(); ++i) {
                check(e.streams[i].ends_with(depth ? "@depth@100ms" : "@trade"), "stream suffix");
                string text = R"({"stream":")" + e.streams[i] + R"(","data":{"s":")" + string(m.pairs[i]) +
                    (depth ? R"(","U":1,"u":7,"b":[["3","4"]],"a":[]}})" : R"(","t":7}})");
                for (int j = 0; j < 1000; ++j)
                    check(parse_event(parser, text, e, 123, false).key == Key{i, depth ? 1u : 0u, 7}, "event parser");
                bool spot = m.endpoint == "spot-ws";
                text = R"({"stream":")" + e.streams[i] + R"(","data":{"E":11,"s":")" + string(m.pairs[i]) +
                    (spot && depth ? R"("}})" : R"(","T":10}})");
                ns ref = spot ? (depth ? 11000 : 10000) : 10000000;
                auto event = parse_event(parser, text, e, ref - 37, true);
                check(event.stamp == -37 && event.key.symbol == i, "signed exchange lag");
            }
        }
    }
    vector<Result> rows(3);
    for (auto& r : rows) {
        r.rtt = {10};
        r.by_symbol.resize(2);
    }
    rows[0].events = {{{0,0,1},100}, {{1,0,1},120}, {{0,2,3},200}, {{0,0,1},110}};
    rows[1].events = {{{0,0,1},107}, {{1,0,1},119}, {{0,1,3},200}};
    compare_events(rows);
    check(rows[0].lag == Samples{0,1} && rows[1].lag == Samples{0,7}, "event comparison");
    check(rows[0].coverage() == 75 && rows[0].wins == 1 && rows[2].lag.empty(), "coverage and failed IP");
    check(ws_score({0,1},0,99.99,10) < ws_score({0,7},0,100,10) &&
          ws_score({0,0},1,100,10) > ws_score({1,1},0,100,10), "ranking");
    rows[1].events = rows[0].events;
    compare_events(rows);
    check(rows[0].wins == 2 && rows[1].wins == 1, "round tie");
    rows[0].events = {{{0,1,7},100}};
    rows[1].events = {{{0,2,7},101}};
    for (auto& r : rows) r.lag.clear();
    compare_events(rows);
    check(rows[0].lag.empty() && rows[1].lag.empty(), "different depth ranges");
    check(qualifiers(rows, 1, true).empty(), "no winner without common events");
    vector<Result> absolute(2);
    for (size_t i = 0; i < absolute.size(); ++i) {
        absolute[i].events = rows[i].events;
        absolute[i].rtt = {10};
        absolute[i].by_symbol.resize(1);
    }
    absolute[0].events.push_back({{0,8,10}, -3});
    compare_events(absolute, true);
    check(absolute[0].lag == Samples{-3,100} && absolute[1].lag == Samples{101}, "independent depth samples");
    check(absolute[0].wins == 1 && absolute[1].wins == 0, "t-diff ranking");
    absolute.resize(1);
    compare_events(absolute, true);
    check(absolute[0].lag.size() == 4 && absolute[0].by_symbol[0].size() == 4, "single IP t-diff");
    rows[2].rtt.clear();
    check(qualifiers(rows, 2, false).size() == 2, "failed IP eliminated");
    rows[0].ip = "winner";
    rows[0].lag = {0};
    rows[1].lag = {1};
    check(qualifiers(rows, 1, true) == vector<string>{"winner"}, "final winner");
    for (size_t count = 1; count <= 300; ++count) {
        size_t left = count;
        while (left > 4) {
            auto stage = stage_for(left, 7);
            size_t remaining = left, passed = 0;
            for (size_t groups = stage.groups; groups; --groups) {
                size_t n = group_size(remaining, groups);
                check(n >= 2 && n <= 4, "WS group size");
                remaining -= n;
                passed += n == 2 ? 1 : 2;
            }
            check(!remaining && passed < left && passed >= 2, "tournament progress");
            left = passed;
        }
        check(stage_for(left, 7).rounds == 7, "final rounds");
    }
    for (auto [count, seconds, rounds] : {Stage{41, 3, 1}, Stage{40, 5, 1}, Stage{17, 5, 1},
                                          Stage{16, 10, 1}, Stage{9, 10, 1}, Stage{8, 10, 2},
                                          Stage{5, 10, 2}, Stage{4, 15, 5}}) {
        auto stage = stage_for(count, 5);
        check(stage.seconds == seconds && stage.rounds == rounds, "WS schedule");
    }
    Window window{2, 15};
    window.ready();
    check(window.start == 0, "premature start");
    auto ready_at = now();
    window.ready();
    check(window.start >= ready_at + second_ns && window.start <= now() + second_ns, "WS warm-up");
    Frame f{};
    string data = "\x81\x03" "ab";
    string_view view = data;
    check(!next_frame(view, f), "partial frame");
    data += "c\x89\x01x";
    view = data;
    check(next_frame(view, f) && f.data == "abc" && next_frame(view, f) && f.opcode == 9 &&
          f.data == "x" && view.empty(), "coalesced frames");
    data = string("\x01\x7f\0\0\0\0\0\1\0\0",10) + string(65536,'a') + "\x80\x01x";
    view = data;
    check(next_frame(view, f) && !f.fin && f.data.size() == 65536 &&
          next_frame(view, f) && f.fin && f.opcode == 0 && f.data == "x", "large fragmented WS");
    string hosts = "127.0.0.1 localhost\r\n1.2.3.4 other.test # BINANCE-EDGE\n";
    string entry = "1.1.1.1 api.test # BINANCE-EDGE\n";
    check(updated_hosts(hosts, "api.test", "1.1.1.1") == hosts + entry, "add host");
    check(updated_hosts(hosts + entry + entry + "# end", "api.test", "2.2.2.2") ==
          hosts + "2.2.2.2 api.test # BINANCE-EDGE\n# end", "replace only own entries");
    cout << "OK\n";
}

// Reserve a whole round, never stagger competing IPs. Charge it at completion
// so even late connection attempts stay inside the rolling five-minute budget.
struct SpotLimit {
    deque<chrono::steady_clock::time_point> attempts;
    void wait(size_t count) {
        check(count <= 300, "Spot WS: over 300 IPs in one round");
        while (attempts.size() + count > 300) {
            auto until = attempts.front() + 5min;
            if (until > chrono::steady_clock::now()) {
                cout << "Waiting for Spot connection budget\n" << flush;
                this_thread::sleep_until(until);
            }
            attempts.pop_front();
        }
    }
};

vector<Result> measure_group(SSL_CTX* ctx, const Endpoint& e, const Source& src,
                             span<const string> ips, int rounds, int seconds, SpotLimit& limit) {
    check(!e.ws || ips.size() <= 4, "too many concurrent WS connections");
    vector<Result> rows;
    for (auto& ip : ips) {
        auto& r = rows.emplace_back();
        r.ip = ip;
        r.by_symbol.resize(e.symbols.size());
    }
    bool spot = e.ws && e.host == "stream.binance.com";
    for (int i = 0; i < rounds; ++i) {
        if (spot) limit.wait(rows.size());
        cout << "Round " << i + 1 << "/" << rounds << '\n' << flush;
        Window window{rows.size(), seconds};
        vector<jthread> workers;
        for (auto& r : rows) {
            r.events.clear();
            try {
                workers.emplace_back([&] {
                    Window* pending = e.ws ? &window : nullptr;
                    try {
                        probe(ctx, e, src, r, pending);
                    } catch (const exception& ex) {
                        if (pending) pending->ready();
                        r.events.clear();
                        if (dynamic_cast<const Disconnect*>(&ex)) ++r.drops;
                        else ++r.errors;
                        cerr << r.ip + ": " + ex.what() + "\n";
                    }
                });
            } catch (const system_error& ex) {
                window.ready();
                ++r.errors;
                cerr << r.ip << ": " << ex.what() << '\n';
            }
        }
        workers.clear();
        if (spot) limit.attempts.insert(limit.attempts.end(), rows.size(), chrono::steady_clock::now());
        if (e.ws) compare_events(rows, src.t_diff);
        if (i + 1 < rounds) this_thread::sleep_for(250ms);
    }
    rank_ips(rows, e, seconds, src.t_diff);
    return rows;
}

string benchmark(SSL_CTX* ctx, const Endpoint& e, const Source& src,
                 const set<string>& ips, int rounds, SpotLimit& limit) {
    vector<string> pool(ips.begin(), ips.end());
    if (!e.ws) {
        auto rows = measure_group(ctx, e, src, pool, rounds, 0, limit);
        check(!rows.front().rtt.empty(), "no successful samples");
        return rows.front().ip;
    }

    mt19937 rng(random_device{}());
    for (int stage = 1; ; ++stage) {
        auto [groups, seconds, repeats] = stage_for(pool.size(), rounds);
        bool final = groups == 1;
        if (!final) ranges::shuffle(pool, rng);
        cout << (final ? "Final" : "Stage " + to_string(stage)) << "  IPs=" << pool.size()
             << "  groups=" << groups << "  " << repeats << " x " << seconds << "s\n";
        vector<string> next;
        span<const string> remaining(pool);
        for (size_t i = 0; i < groups; ++i) {
            size_t n = group_size(remaining.size(), groups - i);
            auto group = remaining.first(n);
            remaining = remaining.subspan(n);
            cout << "Group " << i + 1 << "/" << groups;
            for (auto& ip : group) cout << "  " << ip;
            cout << '\n';
            auto rows = measure_group(ctx, e, src, group, repeats, seconds, limit);
            auto passed = qualifiers(rows, final || n == 2 ? 1 : 2, final);
            if (final) {
                check(!passed.empty(), n > 1 ? "no common events in final" : "no successful samples");
                return passed.front();
            }
            cout << "Qualified:";
            if (passed.empty()) cout << " none";
            for (auto& ip : passed) cout << "  " << ip;
            cout << '\n';
            next.insert(next.end(), passed.begin(), passed.end());
        }
        check(next.size() >= 2, "not enough successful IPs for a final");
        pool = move(next);
    }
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
    vector<bool> streams{false, true}; // Trade, then Depth
    int rounds = 0, seconds = 0;
    bool write = false, only = false, use_cache = false;
    for (int i = 1; i < argc; ++i) {
        string arg = argv[i];
        if (arg == "--self-test") { self_test(); return 0; }
        if (arg == "--help") {
            cout << "mercurius [--endpoint NAME] [--stream-type trade|depth] [--rounds N] [--mode relative|t-diff] [--timestamp app|kernel|nic] "
                    "[--interface IFACE] [--write-host] [--discover-secs N | --use-cache]\n"
                    "mercurius [--endpoint NAME] --discover-only [--discover-secs N]\n"
                    "mercurius --restore-host\n";
            return 0;
        }
        if (arg == "--write-host") { write = true; continue; }
        if (arg == "--discover-only") { only = true; continue; }
        if (arg == "--use-cache") { use_cache = true; continue; }
        check(++i < argc, "missing value for " + arg);
        if (arg == "--endpoint") endpoint = argv[i];
        else if (arg == "--stream-type") {
            string_view type = argv[i];
            check(type == "trade" || type == "depth", "--stream-type expects trade or depth");
            streams = {type == "depth"};
        }
        else if (arg == "--mode") {
            string_view mode = argv[i];
            check(mode == "relative" || mode == "t-diff", "--mode expects relative or t-diff");
            src.t_diff = mode == "t-diff";
        }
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
    ifstream config("config.json");
    check(config.good(), "cannot open config.json");
    auto urls = json::parse(config);
    vector<const Market*> selected;
    for (auto& m : markets)
        if (endpoint.empty() || endpoint == m.endpoint) selected.push_back(&m);
    if (selected.empty()) {
        check(urls.contains(endpoint), "unknown endpoint: " + endpoint);
        selected.push_back(nullptr); // REST
    }
    bool ws = selected.front() != nullptr;
    check(!src.t_diff || (ws && !only), "--mode t-diff requires a WS benchmark");
    check(streams.size() == 2 || (ws && !only), "--stream-type requires a WS benchmark");
    check(!write || !ws, "--write-host requires a REST endpoint");
    if (!rounds) rounds = !ws && (seconds || use_cache) ? 1 : 5;
    unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> ctx(nullptr, SSL_CTX_free);
    if (!only) {
        setup(src);
        ctx.reset(SSL_CTX_new(TLS_client_method()));
        check(ctx && SSL_CTX_set_default_verify_paths(ctx.get()), "TLS trust store");
        SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
        if (ws) cout << "mode=" << (src.t_diff ? "t-diff" : "relative") << "  ";
        cout << "timestamp=" << src.mode << (ws ? "  final rounds=" : "  rounds=") << rounds << '\n';
    }
    dns_check(ares_library_init(ARES_LIB_INIT_ALL));
    SpotLimit limit;
    nlohmann::ordered_json results = nlohmann::ordered_json::object();
    bool failed = false;
    for (auto market : selected) {
        string name = market ? string(market->endpoint) : endpoint;
        string prefix = market ? string(market->prefix) : "";
        if (market && !only) {
            for (bool depth : streams) results[prefix + (depth ? "DepthIp" : "TradeIp")] = "";
        }
        try {
            string url = urls.at(name);
            auto e = parse_url(url, market, streams.front());
            cout << (use_cache ? "Cache " : "DNS ") << e.host << '\n';
            auto ips = discover(e.host, seconds, use_cache);
            check(!ips.empty(), "no DNS A records");
            cout << ips.size() << " unique IPv4 addresses\n";
            for (auto& ip : ips) cout << "  " << ip << '\n';
            if (only) continue;
            if (!market) {
                string winner = benchmark(ctx.get(), e, src, ips, rounds, limit);
                cout << "Winner: " << winner << "  " << e.host << '\n';
                if (write) {
                    change_hosts(e.host, winner);
                    cout << "Updated /etc/hosts\n";
                }
                continue;
            }
            for (bool depth : streams) {
                string field = prefix + (depth ? "DepthIp" : "TradeIp");
                try {
                    if (depth != e.depth) e = parse_url(url, market, depth);
                    cout << field << "  symbols=" << e.symbols.size() << '\n';
                    results[field] = benchmark(ctx.get(), e, src, ips, rounds, limit);
                } catch (const exception& ex) {
                    failed = true;
                    cerr << field << ": " << ex.what() << '\n';
                }
            }
        } catch (const exception& ex) {
            failed = true;
            cerr << name << ": " << ex.what() << '\n';
        }
    }
    ares_library_cleanup();
    if (!results.empty()) {
        cout << "\nUnhuman winners\n";
        for (auto& [field, ip] : results.items())
            printf("  %-24s %s\n", field.c_str(), ip == "" ? "unavailable" : ip.get_ref<const string&>().c_str());
        cout << "\nsCfg\n" << results.dump(4) << '\n';
    }
    return failed ? 1 : 0;
} catch (const exception& ex) {
    cerr << "Error: " << ex.what() << '\n';
    return 1;
}
