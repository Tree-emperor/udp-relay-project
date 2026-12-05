// 中间层软件：三个 UDP 单播通道，按 V2.1 联调稿的 77 B 接口报文转发。
//   假负载口  127.0.0.1:50000  <-> 假负载        127.0.0.1:51000
//   实物口    网卡 IP:50001    <-> 实物工作簇头   簇头 IP:51001
//   虚拟口    127.0.0.1:50002  <-> OMNeT++ 接入  127.0.0.1:51002
// 地址与端口可用命令行参数覆盖，见 printUsage。
#include "udp_common.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#ifndef _WIN32
#include <fcntl.h>
#endif

using namespace midproto;

namespace {

// ---------------------------------------------------------------------------
// 中间层自身统计（不涉及协议变更）。
//
// 原则：
//   1. 转发路径只做整数自增和定长事件写入，不新增系统调用、不加锁、不起线程。
//   2. 输出走非阻塞 UDP 定时快照；发送失败只计数，不阻塞、不重试、不影响转发。
//   3. 计数器是准确值；事件环是尽力而为的排障流水，环满时覆盖最旧一条并计数。
//   4. 统计只读网口头和已在校验的字段（长度、来源/类型、CRC、B0、源 ID、序号），
//      不解析 75 B 内容区的业务字段，75 B 仍原样转交。
// 事件数组各元素顺序（见 README「中间层自身统计」）：
//   [atMs, input, exit, source, type, seq, status, detail, gapFrom, gapTo, elapsedUs]
// ---------------------------------------------------------------------------
static const unsigned short STATS_PEER_PORT = 51003;      // 统计接收端（示例端口）
static const std::size_t STATS_EVENT_CAPACITY = 256;      // 事件环容量
static const std::size_t STATS_EVENTS_PER_DATAGRAM = 16;  // 单个数据报最多带的事件数
static const std::size_t STATS_DATAGRAMS_PER_TICK = 4;    // 每个快照周期最多发的事件数据报
static const std::size_t STATS_BUFFER_SIZE = 1400;        // 单个数据报上限，避免分片
static const std::size_t STATS_EVENT_RESERVE = 80;        // 单条事件的预留字节数

enum EventStatus {
    EV_OK = 0,        // 已转发
    EV_LENGTH,        // 包长不是 77 B
    EV_COMBO,         // 来源/类型为预留组合
    EV_CRC,           // CRC 校验失败
    EV_DUPLICATE,     // 序号窗口判为旧包或重复包
    EV_EXIT,          // 出口选择失败，detail 为 ExitReject
    EV_RESYNC,        // d=1024 重同步
    EV_GAP,           // 缺号等待超时后跳包
    EV_RECV_ERROR,    // recvfrom 可恢复错误，detail 为套接字错误码
    EV_SEND_ERROR     // sendto 可恢复错误，detail 为套接字错误码
};

enum ExitReject {
    REJECT_NONE = 0,
    REJECT_DUMMY_SOURCE_ON_NODE_PORT,  // 侧口收到来源 00
    REJECT_UNKNOWN_EXECUTOR,           // 假负载口 B0 不是 01/02
    REJECT_SOURCE_SIDE_MISMATCH,       // 业务注入源 ID 归属与 B0 不一致
    REJECT_UNEXPECTED_TYPE             // 侧口类型不在 000/001/010/100/101
};

// 计时：Windows 用 QueryPerformanceCounter，其他平台用 steady_clock，
// 与既有 local elapsed 口径一致；转发路径不额外读时钟。
#ifdef _WIN32
typedef LARGE_INTEGER TickPoint;
inline TickPoint readTick() {
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return value;
}
#else
typedef std::chrono::steady_clock::time_point TickPoint;
inline TickPoint readTick() { return std::chrono::steady_clock::now(); }
#endif

struct Clock {
    TickPoint start;
#ifdef _WIN32
    long long frequency;
    Clock() : start(readTick()), frequency(0) {
        LARGE_INTEGER value;
        if (QueryPerformanceFrequency(&value) && value.QuadPart > 0)
            frequency = value.QuadPart;
    }
#else
    Clock() : start(readTick()) {}
#endif

    double msSinceStart(const TickPoint& point) const {
#ifdef _WIN32
        if (frequency <= 0) return 0.0;
        return static_cast<double>(point.QuadPart - start.QuadPart) * 1000.0 /
               static_cast<double>(frequency);
#else
        return std::chrono::duration<double, std::milli>(point - start).count();
#endif
    }
};

struct Latency {
    unsigned long count;
    double sumUs;
    double minUs;
    double maxUs;

    Latency() : count(0), sumUs(0.0), minUs(0.0), maxUs(0.0) {}

    void add(double us) {
        if (count == 0 || us < minUs) minUs = us;
        if (count == 0 || us > maxUs) maxUs = us;
        ++count;
        sumUs += us;
    }

    double meanUs() const { return count ? sumUs / static_cast<double>(count) : 0.0; }
};

struct StatsEvent {
    unsigned long atMs;
    unsigned char input;
    signed char exitIndex;   // 出口通道，-1 表示未转交
    unsigned char source;
    unsigned char type;
    unsigned short sequence;
    unsigned char status;
    unsigned int detail;
    unsigned short gapFrom;
    unsigned short gapTo;
    unsigned int elapsedUs;
};

struct Stats {
    unsigned long snapshots;
    unsigned long sendErrors;
    unsigned long encodeErrors;
    unsigned long eventsSent;
    unsigned long eventsDropped;
    double lastSnapshotMs;
    std::size_t writeIndex;
    std::size_t readIndex;
    std::size_t pending;
    StatsEvent events[STATS_EVENT_CAPACITY];

    Stats()
        : snapshots(0), sendErrors(0), encodeErrors(0), eventsSent(0),
          eventsDropped(0), lastSnapshotMs(0.0), writeIndex(0), readIndex(0),
          pending(0) {}

    void record(const StatsEvent& event) {
        events[writeIndex] = event;
        writeIndex = (writeIndex + 1) % STATS_EVENT_CAPACITY;
        if (pending == STATS_EVENT_CAPACITY) {
            readIndex = (readIndex + 1) % STATS_EVENT_CAPACITY;
            ++eventsDropped;
        } else {
            ++pending;
        }
    }
};

struct StatsSink {
    SocketHandle sock;
    sockaddr_in peer;
    bool enabled;

    StatsSink() : sock(INVALID_UDP_SOCKET), enabled(false) {
        std::memset(&peer, 0, sizeof(peer));
    }
};

struct Endpoint {
    std::string ip;
    unsigned short port;
    Endpoint() : ip("127.0.0.1"), port(0) {}
    Endpoint(const char* address, unsigned short p) : ip(address), port(p) {}
};

int lastSocketError() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

// ICMP 反馈类错误：UDP 无连接，对端未启动或中途消失都会让本机协议栈收到
// 端口/主机不可达，并把它报给套接字。这类错误不代表中间层自身故障，
// 不能因此退出，否则启动顺序会决定中间层能否存活。
bool isTransientSocketError(int error) {
#ifdef _WIN32
    return error == WSAECONNRESET ||     // 10054 对端端口不可达
           error == WSAENETRESET ||      // 10052 网络复位
           error == WSAEHOSTUNREACH ||   // 10065 主机不可达
           error == WSAENETUNREACH ||    // 10051 网络不可达
           error == WSAETIMEDOUT ||      // 10060 超时
           error == WSAEWOULDBLOCK ||    // 10035 暂时无数据
           error == WSAEINTR;            // 10004 被中断
#else
    return error == ECONNREFUSED || error == ENETRESET || error == ENETUNREACH ||
           error == EHOSTUNREACH || error == ETIMEDOUT || error == EAGAIN ||
           error == EWOULDBLOCK || error == EINTR;
#endif
}

// Windows 的 UDP 套接字默认把 ICMP 端口不可达上报为 WSAECONNRESET。
// 中间层是对等转发，关掉该上报即可从源头避免"对端没起来就退出"。
void disableUdpConnReset(SocketHandle sock) {
#ifdef _WIN32
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
    int behavior = 0;  // 0 = 不再把 ICMP 端口不可达上报给应用
    DWORD returned = 0;
    if (WSAIoctl(sock, SIO_UDP_CONNRESET, &behavior, sizeof(behavior), NULL, 0,
                 &returned, NULL, NULL) == SOCKET_ERROR) {
        // 关不掉也没关系：recvfrom/sendto 仍按可恢复错误处理。
        std::fprintf(stderr, "WSAIoctl(SIO_UDP_CONNRESET) failed: WSA error %d\n",
                     WSAGetLastError());
    }
#else
    (void)sock;
#endif
}

enum SendResult {
    SEND_OK = 0,
    SEND_TRANSIENT,  // ICMP 反馈类失败：本包丢弃，通道继续工作
    SEND_FATAL       // 套接字本身不可用：无法继续转发
};

struct Channel {
    SocketHandle sock;
    const char* name;
    Endpoint local;
    Endpoint peer;
    SequenceWindow window;
    unsigned short txSequence;
    unsigned short lastSequence;
    bool hasSequence;
    unsigned long received;
    unsigned long forwarded;
    unsigned long dropped;
    unsigned long crcErrors;
    // 自身统计：按入口通道归集，计数与事件分开，计数始终准确。
    unsigned long formatErrors;
    unsigned long commands;         // 来源 00 的假负载指令（001/010/011）
    unsigned long acks;             // 收到的 100 执行回执
    unsigned long results;          // 收到的 101 业务接收结果
    unsigned long nodeFrames;       // 收到的 000/001/010 节点报文
    unsigned long duplicates;       // 序号窗口剔除的旧包/重复包
    unsigned long resyncs;          // d=1024 重同步次数
    unsigned long gaps;             // 缺号超时跳包次数
    unsigned long missing;          // 累计缺失序号个数
    unsigned long timeoutForwards;  // 缺号超时后才补发的包数
    unsigned long recvErrors;       // recvfrom 可恢复错误（ICMP 不可达、超时等）
    unsigned long sendErrors;       // sendto 可恢复错误，本包已丢弃
    Latency latency;                // 立即转发耗时，recvfrom 前到 sendto 返回后

    Channel()
        : sock(INVALID_UDP_SOCKET), name(""), txSequence(0),
          lastSequence(0), hasSequence(false),
          received(0), forwarded(0), dropped(0), crcErrors(0),
          formatErrors(0), commands(0), acks(0), results(0), nodeFrames(0),
          duplicates(0), resyncs(0), gaps(0), missing(0),
          timeoutForwards(0), recvErrors(0), sendErrors(0) {}
};

struct Options {
    Endpoint dummyListen;
    Endpoint realListen;
    Endpoint virtualListen;
    Endpoint dummyPeer;
    Endpoint realPeer;
    Endpoint virtualPeer;
    std::size_t windowSize;
    std::size_t timeoutMs;
    DeploymentTable deploy;
    Endpoint statsPeer;
    std::size_t statsIntervalMs;
    bool ignoreUdpConnReset;   // 默认关掉 ICMP 端口不可达上报

    Options()
        : dummyListen("127.0.0.1", DUMMY_LISTEN_PORT),
          realListen("0.0.0.0", REAL_LISTEN_PORT),
          virtualListen("127.0.0.1", VIRTUAL_LISTEN_PORT),
          dummyPeer("127.0.0.1", DUMMY_PEER_PORT),
          realPeer("127.0.0.1", REAL_PEER_PORT),
          virtualPeer("127.0.0.1", VIRTUAL_PEER_PORT),
          windowSize(64), timeoutMs(300),
          statsPeer("127.0.0.1", STATS_PEER_PORT), statsIntervalMs(1000),
          ignoreUdpConnReset(true) {}
};

void printUsage(const char* program) {
    std::printf(
        "Usage: %s [options]\n"
        "  --dummy-local=IP:PORT     假负载口本地端点 (default 127.0.0.1:50000)\n"
        "  --real-local=IP:PORT      实物口本地端点   (default 0.0.0.0:50001)\n"
        "  --virtual-local=IP:PORT   虚拟口本地端点   (default 127.0.0.1:50002)\n"
        "  --dummy-peer=IP:PORT      假负载对端       (default 127.0.0.1:51000)\n"
        "  --real-peer=IP:PORT       实物簇头对端     (default 127.0.0.1:51001)\n"
        "  --virtual-peer=IP:PORT    OMNeT++ 对端     (default 127.0.0.1:51002)\n"
        "  --window=N                乱序窗口，1~1023 (default 64)\n"
        "  --timeout-ms=N            缺号等待超时     (default 300)\n"
        "  --deploy=real=1-6;virtual=7-24   部署表，核对业务源 ID 归属\n"
        "  --stats-peer=IP:PORT      自身统计推送对端 (default 127.0.0.1:51003)\n"
        "  --stats-interval-ms=N     统计快照周期，0 关闭 (default 1000)\n"
        "  --udp-connreset=ignore|report  是否关闭 ICMP 端口不可达上报\n"
        "                             (default ignore；report 保留系统默认上报，\n"
        "                              但可恢复错误仍不会让中间层退出)\n"
        "  --config=PATH             INI 配置文件，覆盖上述端点/窗口/部署表\n"
        "  --version                 打印协议版本后退出\n"
        "Ctrl+C to stop.\n", program);
}

bool splitEndpoint(const std::string& text, Endpoint* result) {
    const std::size_t colon = text.find_last_of(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= text.size())
        return false;
    const std::string port = text.substr(colon + 1);
    char* end = NULL;
    const long value = std::strtol(port.c_str(), &end, 10);
    if (end == port.c_str() || *end != '\0' || value < 1 || value > 65535)
        return false;
    result->ip = text.substr(0, colon);
    result->port = static_cast<unsigned short>(value);
    return true;
}

bool parseUnsigned(const std::string& text, std::size_t* result) {
    char* end = NULL;
    const unsigned long value = std::strtoul(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0') return false;
    *result = static_cast<std::size_t>(value);
    return true;
}

bool applyConfigValue(Options* options, const std::string& key,
                      const std::string& value) {
    Endpoint endpoint("", 0);
    if (key == "dummy-local") {
        if (!splitEndpoint(value, &endpoint)) return false;
        options->dummyListen = endpoint;
    } else if (key == "real-local") {
        if (!splitEndpoint(value, &endpoint)) return false;
        options->realListen = endpoint;
    } else if (key == "virtual-local") {
        if (!splitEndpoint(value, &endpoint)) return false;
        options->virtualListen = endpoint;
    } else if (key == "dummy-peer") {
        if (!splitEndpoint(value, &endpoint)) return false;
        options->dummyPeer = endpoint;
    } else if (key == "real-peer") {
        if (!splitEndpoint(value, &endpoint)) return false;
        options->realPeer = endpoint;
    } else if (key == "virtual-peer") {
        if (!splitEndpoint(value, &endpoint)) return false;
        options->virtualPeer = endpoint;
    } else if (key == "window") {
        if (!parseUnsigned(value, &options->windowSize)) return false;
    } else if (key == "timeout-ms") {
        if (!parseUnsigned(value, &options->timeoutMs)) return false;
    } else if (key == "deploy") {
        if (!options->deploy.load(value)) {
            std::fprintf(stderr, "Invalid deploy table: %s\n", value.c_str());
            return false;
        }
    } else if (key == "stats-peer") {
        if (!splitEndpoint(value, &endpoint)) return false;
        options->statsPeer = endpoint;
    } else if (key == "stats-interval-ms") {
        if (!parseUnsigned(value, &options->statsIntervalMs)) return false;
    } else if (key == "udp-connreset") {
        if (value == "ignore") options->ignoreUdpConnReset = true;
        else if (value == "report") options->ignoreUdpConnReset = false;
        else return false;
    }
    return true;
}

bool parseOptions(int argc, char** argv, Options* options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg.compare(0, 9, "--config=") == 0) {
            std::map<std::string, std::string> values;
            if (!loadIni(arg.substr(9).c_str(), &values)) {
                std::fprintf(stderr, "Cannot read config file: %s\n",
                             arg.substr(9).c_str());
                return false;
            }
            for (std::map<std::string, std::string>::const_iterator it = values.begin();
                 it != values.end(); ++it) {
                if (!applyConfigValue(options, it->first, it->second)) return false;
            }
        }
    }

    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]);
            return false;
        }
        if (arg == "--version") {
            std::printf("Middle-layer protocol version: %s\n", PROTOCOL_VERSION);
            return false;
        }
        if (arg.compare(0, 9, "--config=") == 0) continue;
        const std::size_t equals = arg.find('=');
        if (equals == std::string::npos) {
            std::fprintf(stderr, "Bad argument: %s\n", arg.c_str());
            return false;
        }
        const std::string key = arg.substr(0, equals);
        const std::string value = arg.substr(equals + 1);
        Endpoint endpoint;
        if (key == "--dummy-local") {
            if (!splitEndpoint(value, &endpoint)) return false;
            options->dummyListen = endpoint;
        } else if (key == "--real-local") {
            if (!splitEndpoint(value, &endpoint)) return false;
            options->realListen = endpoint;
        } else if (key == "--virtual-local") {
            if (!splitEndpoint(value, &endpoint)) return false;
            options->virtualListen = endpoint;
        } else if (key == "--dummy-peer") {
            if (!splitEndpoint(value, &endpoint)) return false;
            options->dummyPeer = endpoint;
        } else if (key == "--real-peer") {
            if (!splitEndpoint(value, &endpoint)) return false;
            options->realPeer = endpoint;
        } else if (key == "--virtual-peer") {
            if (!splitEndpoint(value, &endpoint)) return false;
            options->virtualPeer = endpoint;
        } else if (key == "--window") {
            if (!parseUnsigned(value, &options->windowSize)) return false;
        } else if (key == "--timeout-ms") {
            if (!parseUnsigned(value, &options->timeoutMs)) return false;
        } else if (key == "--deploy") {
            if (!applyConfigValue(options, "deploy", value)) return false;
        } else if (key == "--stats-peer") {
            if (!splitEndpoint(value, &endpoint)) return false;
            options->statsPeer = endpoint;
        } else if (key == "--stats-interval-ms") {
            if (!parseUnsigned(value, &options->statsIntervalMs)) return false;
        } else if (key == "--udp-connreset") {
            if (value == "ignore") options->ignoreUdpConnReset = true;
            else if (value == "report") options->ignoreUdpConnReset = false;
            else {
                std::fputs("--udp-connreset must be ignore or report\n", stderr);
                return false;
            }
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", key.c_str());
            return false;
        }
    }
    if (options->windowSize < 1 || options->windowSize > 1023) {
        std::fputs("--window must be 1..1023\n", stderr);
        return false;
    }
    return true;
}

bool preparePeer(const Endpoint& endpoint, sockaddr_in* address) {
    std::memset(address, 0, sizeof(*address));
    address->sin_family = AF_INET;
    address->sin_port = htons(endpoint.port);
    return parseIPv4(endpoint.ip.c_str(), &address->sin_addr);
}

bool openChannel(Channel* channel, const Endpoint& listen,
                 const Endpoint& peer, std::size_t windowSize,
                 bool ignoreUdpConnReset) {
    channel->local = listen;
    channel->peer = peer;
    channel->window = SequenceWindow(windowSize);

    sockaddr_in local = {};
    local.sin_family = AF_INET;
    local.sin_port = htons(listen.port);
    if (!parseIPv4(listen.ip.c_str(), &local.sin_addr)) {
        std::fprintf(stderr, "%s: invalid local IP %s\n", channel->name, listen.ip.c_str());
        return false;
    }
    channel->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (channel->sock == INVALID_UDP_SOCKET) {
        socketError("socket");
        return false;
    }
    if (ignoreUdpConnReset) disableUdpConnReset(channel->sock);
    int reuse = 1;
    setsockopt(channel->sock, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse), sizeof(reuse));
    // Win7 默认接收缓冲区约 8 KiB，突发时容易溢出；联调时放大到 1 MiB。
    const int bufferSize = 1024 * 1024;
    setsockopt(channel->sock, SOL_SOCKET, SO_RCVBUF,
               reinterpret_cast<const char*>(&bufferSize), sizeof(bufferSize));
    if (bind(channel->sock, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) < 0) {
        socketError("bind");
        closeSocket(channel->sock);
        channel->sock = INVALID_UDP_SOCKET;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// 统计辅助：编码、记录与推送。全部在主循环内就地完成，无堆分配、无阻塞。
// ---------------------------------------------------------------------------
bool appendText(char* buffer, std::size_t capacity, std::size_t* offset,
                const char* format, ...) {
    if (*offset >= capacity) return false;
    va_list args;
    va_start(args, format);
    const int written = std::vsnprintf(buffer + *offset, capacity - *offset, format, args);
    va_end(args);
    if (written < 0 || static_cast<std::size_t>(written) >= capacity - *offset)
        return false;
    *offset += static_cast<std::size_t>(written);
    return true;
}

Header makeHeader(unsigned char source, unsigned char type, unsigned short sequence) {
    Header header;
    header.source = source;
    header.type = type;
    header.sequence = sequence;
    return header;
}

// 事件写入：定长结构体覆盖写环，不分配内存。
void recordEvent(Stats* stats, const Clock& clock, const TickPoint& tick,
                 int input, int exitIndex, const Header& header, unsigned char status,
                 unsigned int detail, unsigned short gapFrom, unsigned short gapTo,
                 double elapsedUs) {
    StatsEvent event;
    event.atMs = static_cast<unsigned long>(clock.msSinceStart(tick));
    event.input = static_cast<unsigned char>(input);
    event.exitIndex = static_cast<signed char>(exitIndex);
    event.source = header.source;
    event.type = header.type;
    event.sequence = header.sequence;
    event.status = status;
    event.detail = detail;
    event.gapFrom = gapFrom;
    event.gapTo = gapTo;
    event.elapsedUs = elapsedUs > 0.0 ? static_cast<unsigned int>(elapsedUs) : 0u;
    stats->record(event);
}

// 按来源与类型归集：只读网口头，不碰 75 B 内容区。
// 来源 00 的 001/010/011 是假负载指令，不能与节点侧同类型码混计。
void noteType(Channel* channel, const Header& header) {
    if (header.source == SOURCE_DUMMY) {
        ++channel->commands;
        return;
    }
    if (header.type == TYPE_ACK) ++channel->acks;
    else if (header.type == TYPE_RESULT) ++channel->results;
    else if (header.type == TYPE_BUSINESS || header.type == TYPE_NETWORK ||
             header.type == TYPE_OAM) ++channel->nodeFrames;
}

// 序号窗口结果归集：重复、重同步、缺号区间。
// received 非空时（accept 路径）事件带上真实来源/类型；超时跳号路径缺的那个包
// 无从得知，来源/类型留 0。
void noteWindow(Channel* channel, int input, const WindowResult& result,
                Stats* stats, const Clock& clock, const TickPoint& tick,
                const Header* received) {
    if (result.duplicate) {
        ++channel->duplicates;
        const Header header = received ? *received : makeHeader(0, 0, result.gapTo);
        recordEvent(stats, clock, tick, input, -1, header, EV_DUPLICATE, 0, 0, 0, 0.0);
    }
    unsigned int missing = 0;
    if (result.gapReported)
        missing = static_cast<unsigned int>(
            (result.gapTo - result.gapFrom) & SEQUENCE_MASK);
    if (result.resync) {
        ++channel->resyncs;
        const Header header = received ? *received : makeHeader(0, 0, result.gapTo);
        recordEvent(stats, clock, tick, input, -1, header, EV_RESYNC, missing,
                    result.gapFrom, result.gapTo, 0.0);
    }
    if (result.gapReported) {
        channel->missing += missing;
        if (!result.resync) {
            ++channel->gaps;
            recordEvent(stats, clock, tick, input, -1, makeHeader(0, 0, result.gapTo),
                        EV_GAP, missing, result.gapFrom, result.gapTo, 0.0);
        }
    }
}

// 统计推送口：非阻塞 UDP，不绑定固定端口；打不开只告警并关闭统计，
// 绝不影响转发。
bool openStatsSink(StatsSink* sink, const Endpoint& peer, bool ignoreUdpConnReset) {
    if (!preparePeer(peer, &sink->peer)) {
        std::fprintf(stderr, "stats: invalid peer IP %s; stats disabled\n",
                     peer.ip.c_str());
        return false;
    }
    sink->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sink->sock == INVALID_UDP_SOCKET) {
        socketError("stats socket");
        return false;
    }
    if (ignoreUdpConnReset) disableUdpConnReset(sink->sock);
#ifdef _WIN32
    u_long nonBlocking = 1;
    ioctlsocket(sink->sock, FIONBIO, &nonBlocking);
#else
    const int flags = fcntl(sink->sock, F_GETFL, 0);
    if (flags >= 0) fcntl(sink->sock, F_SETFL, flags | O_NONBLOCK);
#endif
    sink->enabled = true;
    return true;
}

void sendStatsDatagram(StatsSink* sink, Stats* stats, const char* buffer,
                       std::size_t length) {
    const int sent = static_cast<int>(sendto(sink->sock, buffer,
        static_cast<int>(length), 0,
        reinterpret_cast<const sockaddr*>(&sink->peer), sizeof(sink->peer)));
    if (sent != static_cast<int>(length)) ++stats->sendErrors;
}

// 计数快照：一份 JSON 数据报，三条通道的计数、序号异常与转发时延。
void sendStatsSnapshot(StatsSink* sink, Stats* stats, const Channel* channels,
                       const Options& options, const Clock& clock,
                       unsigned long formatErrors) {
    char buffer[STATS_BUFFER_SIZE];
    std::size_t offset = 0;
    ++stats->snapshots;
    const unsigned long uptimeMs = static_cast<unsigned long>(
        clock.msSinceStart(readTick()));
    bool ok = appendText(buffer, sizeof(buffer), &offset,
        "{\"kind\":\"snapshot\",\"version\":\"%s\",\"uptime_ms\":%lu,"
        "\"interval_ms\":%lu,\"window\":%lu,\"timeout_ms\":%lu,\"deploy\":\"%s\","
        "\"format_errors\":%lu,\"channels\":[",
        PROTOCOL_VERSION, uptimeMs,
        static_cast<unsigned long>(options.statsIntervalMs),
        static_cast<unsigned long>(options.windowSize),
        static_cast<unsigned long>(options.timeoutMs),
        options.deploy.description().c_str(), formatErrors);
    for (int i = 0; ok && i < 3; ++i) {
        const Channel& channel = channels[i];
        ok = appendText(buffer, sizeof(buffer), &offset,
            "%s{\"name\":\"%s\",\"local\":\"%s:%u\",\"peer\":\"%s:%u\","
            "\"received\":%lu,\"forwarded\":%lu,\"dropped\":%lu,\"format\":%lu,"
            "\"crc\":%lu,\"command\":%lu,\"ack\":%lu,\"result\":%lu,\"node\":%lu,"
            "\"duplicate\":%lu,\"resync\":%lu,\"gap\":%lu,\"missing\":%lu,"
            "\"timeout_forward\":%lu,\"recv_error\":%lu,\"send_error\":%lu,"
            "\"latency_us\":{\"n\":%lu,\"mean\":%.3f,\"min\":%.3f,\"max\":%.3f}}",
            i ? "," : "", channel.name,
            channel.local.ip.c_str(), static_cast<unsigned>(channel.local.port),
            channel.peer.ip.c_str(), static_cast<unsigned>(channel.peer.port),
            channel.received, channel.forwarded, channel.dropped,
            channel.formatErrors, channel.crcErrors, channel.commands,
            channel.acks, channel.results,
            channel.nodeFrames, channel.duplicates, channel.resyncs, channel.gaps,
            channel.missing, channel.timeoutForwards, channel.recvErrors,
            channel.sendErrors,
            channel.latency.count, channel.latency.meanUs(),
            channel.latency.minUs, channel.latency.maxUs);
    }
    if (ok) {
        ok = appendText(buffer, sizeof(buffer), &offset,
            "],\"stats\":{\"snapshots\":%lu,\"send_errors\":%lu,"
            "\"encode_errors\":%lu,\"events_sent\":%lu,\"events_dropped\":%lu,"
            "\"events_pending\":%lu}}",
            stats->snapshots, stats->sendErrors, stats->encodeErrors,
            stats->eventsSent, stats->eventsDropped,
            static_cast<unsigned long>(stats->pending));
    }
    if (!ok) {
        ++stats->encodeErrors;
        return;
    }
    sendStatsDatagram(sink, stats, buffer, offset);
}

// 事件流水：每个周期最多发 STATS_DATAGRAMS_PER_TICK 个数据报，
// 剩余留在环里等下一周期；环满则覆盖最旧一条（已计数）。
void flushStatsEvents(StatsSink* sink, Stats* stats) {
    for (std::size_t datagram = 0;
         datagram < STATS_DATAGRAMS_PER_TICK && stats->pending > 0; ++datagram) {
        char buffer[STATS_BUFFER_SIZE];
        std::size_t offset = 0;
        std::size_t sent = 0;
        bool ok = appendText(buffer, sizeof(buffer), &offset,
                             "{\"kind\":\"events\",\"e\":[");
        while (ok && sent < STATS_EVENTS_PER_DATAGRAM && stats->pending > 0) {
            if (STATS_BUFFER_SIZE - offset < STATS_EVENT_RESERVE) break;
            const StatsEvent& event = stats->events[stats->readIndex];
            ok = appendText(buffer, sizeof(buffer), &offset,
                "%s[%lu,%u,%d,%u,%u,%u,%u,%u,%u,%u,%u]",
                sent ? "," : "",
                event.atMs, static_cast<unsigned>(event.input),
                static_cast<int>(event.exitIndex), static_cast<unsigned>(event.source),
                static_cast<unsigned>(event.type),
                static_cast<unsigned>(event.sequence),
                static_cast<unsigned>(event.status), event.detail,
                static_cast<unsigned>(event.gapFrom),
                static_cast<unsigned>(event.gapTo), event.elapsedUs);
            stats->readIndex = (stats->readIndex + 1) % STATS_EVENT_CAPACITY;
            --stats->pending;
            ++sent;
        }
        if (!ok || sent == 0) {
            if (!ok) ++stats->encodeErrors;
            break;
        }
        if (!appendText(buffer, sizeof(buffer), &offset, "]}")) {
            ++stats->encodeErrors;
            break;
        }
        stats->eventsSent += static_cast<unsigned long>(sent);
        sendStatsDatagram(sink, stats, buffer, offset);
    }
}

// 每个快照周期调用一次：先发计数快照，再发事件流水。
void pushStats(StatsSink* sink, Stats* stats, const Channel* channels,
               const Options& options, const Clock& clock,
               unsigned long formatErrors) {
    if (!sink->enabled) return;
    sendStatsSnapshot(sink, stats, channels, options, clock, formatErrors);
    flushStatsEvents(sink, stats);
}

// 出口发送。失败时分两类：ICMP 反馈类（对端没起来、主机不可达等）只丢这一包，
// 通道继续工作；套接字本身不可用才让中间层退出。
// 发送失败的包仍然消耗一个出口序号，避免同一序号承载两份内容。
SendResult sendOnChannel(Channel* channel, const unsigned char* payload,
                         int* errorOut) {
    unsigned char packet[PACKET_SIZE];
    std::memcpy(packet + HEADER_SIZE, payload + HEADER_SIZE, CONTENT_SIZE);
    // 来源与类型都在网口头的高字节，必须整体解码后再按出口重编号。
    const Header incoming = readHeader(payload);
    writeHeader(packet, incoming.source, incoming.type, channel->txSequence);
    channel->txSequence = static_cast<unsigned short>((channel->txSequence + 1) & SEQUENCE_MASK);

    *errorOut = 0;
    sockaddr_in destination = {};
    if (!preparePeer(channel->peer, &destination)) return SEND_FATAL;
    const int sent = static_cast<int>(sendto(channel->sock,
        reinterpret_cast<const char*>(packet), PACKET_SIZE, 0,
        reinterpret_cast<const sockaddr*>(&destination), sizeof(destination)));
    if (sent < 0) {
        *errorOut = lastSocketError();
        return isTransientSocketError(*errorOut) ? SEND_TRANSIENT : SEND_FATAL;
    }
    if (sent != static_cast<int>(PACKET_SIZE)) return SEND_FATAL;
    return SEND_OK;
}

// 4.1 中间层如何选择出口。返回 -1 表示本包不应转交。
// 统计需要知道拒收原因与入口通道，因此多带两个出参。
int chooseExit(int input, const unsigned char* payload, const Header& header,
               unsigned long* formatErrors, Channel* inputChannel,
               const DeploymentTable* deploy, ExitReject* reject) {
    *reject = REJECT_NONE;
    if (input == 0) {  // 假负载测试口：来源 00，按内容区 B0 选择出口。
        if (header.source != SOURCE_DUMMY) {
            std::printf("Format error: dummy port got source=%s (seq=%u)\n",
                        sourceName(header.source), (unsigned)header.sequence);
            ++*formatErrors;
            ++inputChannel->formatErrors;
            *reject = REJECT_DUMMY_SOURCE_ON_NODE_PORT;
            return -1;
        }
        const unsigned char side = content(payload)[0];
        if (side != SIDE_REAL && side != SIDE_VIRTUAL) {
            std::printf("Format error: unknown executor B0=0x%02X (seq=%u)\n",
                        (unsigned)side, (unsigned)header.sequence);
            ++*formatErrors;
            ++inputChannel->formatErrors;
            *reject = REJECT_UNKNOWN_EXECUTOR;
            return -1;
        }
        // 4.1：源侧核对业务源 ID 的归属。部署表格式未在文档中定义，
        // 用可配置默认表（1~6 实物、7~24 虚拟）完成核对。
        if (header.type == TYPE_INJECT) {
            const unsigned char sourceId = content(payload)[3];
            if (!deploy->belongs(sourceId, side)) {
                std::printf("Format error: inject source ID %u belongs to %s, "
                            "but executor B0=0x%02X (seq=%u)\n",
                            (unsigned)sourceId, sideName(deploy->sideOf(sourceId)),
                            (unsigned)side, (unsigned)header.sequence);
                ++*formatErrors;
                ++inputChannel->formatErrors;
                *reject = REJECT_SOURCE_SIDE_MISMATCH;
                return -1;
            }
        }
        if (side == SIDE_REAL) return 1;
        return 2;
    }

    // 实物或虚拟侧口。
    if (header.source == SOURCE_DUMMY) {
        std::printf("Format error: node port got dummy source (seq=%u)\n",
                    (unsigned)header.sequence);
        ++*formatErrors;
        ++inputChannel->formatErrors;
        *reject = REJECT_DUMMY_SOURCE_ON_NODE_PORT;
        return -1;
    }
    if (header.type == TYPE_ACK || header.type == TYPE_RESULT)
        return 0;  // 回执、最终接收结果回送假负载口，标明生成侧。
    if (header.type == TYPE_BUSINESS || header.type == TYPE_NETWORK ||
        header.type == TYPE_OAM) {
        // 当前简化策略：侧口收到的节点报文一律送另一侧，实现"跨虚实域单播"。
        // 虚拟到虚拟由 OMNeT++ 在模型内交换，实物内部走实物无线链路；
        // 待项目报文寻址字段定稿后，改为按当前无线下一跳和作用范围选侧。
        return input == 1 ? 2 : 1;
    }
    std::printf("Format error: unexpected type=%u from %s (seq=%u)\n",
                (unsigned)header.type, sourceName(header.source),
                (unsigned)header.sequence);
    ++*formatErrors;
    ++inputChannel->formatErrors;
    *reject = REJECT_UNEXPECTED_TYPE;
    return -1;
}

void reportWindow(int input, const Channel* channel, const WindowResult& result) {
    if (result.duplicate)
        std::printf("%s: old/duplicate seq=%u dropped\n",
                    channel->name, (unsigned)result.gapTo);
    if (result.resync)
        std::printf("%s: d=1024, resync to seq=%u\n", channel->name,
                    (unsigned)result.gapTo);
    if (result.gapReported)
        std::printf("%s: missing seq %u..%u, skip to %u\n", channel->name,
                    (unsigned)result.gapFrom,
                    static_cast<unsigned>((result.gapTo - 1) & SEQUENCE_MASK),
                    (unsigned)result.gapTo);
    (void)input;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, NULL, _IONBF, 0);
    Options options;
    if (!parseOptions(argc, argv, &options)) return 1;
    if (!initSockets()) return 1;

    Channel channels[3];
    channels[0].name = "dummy";
    channels[1].name = "real";
    channels[2].name = "virtual";
    bool opened[3] = {false, false, false};
    unsigned long formatErrors = 0;
    Clock clock;
    Stats stats;
    StatsSink statsSink;
    int result = 1;
    do {
        // 对端地址非法属于配置错误，启动时就报出来，不留到转发时才发现。
        {
            sockaddr_in probe = {};
            const Endpoint* peers[3] = {&options.dummyPeer, &options.realPeer,
                                        &options.virtualPeer};
            const char* names[3] = {"dummy", "real", "virtual"};
            bool peerInvalid = false;
            for (int i = 0; i < 3 && !peerInvalid; ++i) {
                if (preparePeer(*peers[i], &probe)) continue;
                std::fprintf(stderr, "%s: invalid peer IP %s\n", names[i],
                             peers[i]->ip.c_str());
                peerInvalid = true;
            }
            if (peerInvalid) break;
        }
        if (!openChannel(&channels[0], options.dummyListen, options.dummyPeer,
                         options.windowSize, options.ignoreUdpConnReset)) break;
        opened[0] = true;
        if (!openChannel(&channels[1], options.realListen, options.realPeer,
                         options.windowSize, options.ignoreUdpConnReset)) break;
        opened[1] = true;
        if (!openChannel(&channels[2], options.virtualListen, options.virtualPeer,
                         options.windowSize, options.ignoreUdpConnReset)) break;
        opened[2] = true;

#ifdef _WIN32
        LARGE_INTEGER frequency;
        if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) {
            std::fputs("QueryPerformanceFrequency failed.\n", stderr);
            break;
        }
#endif
        std::printf("Protocol version=%s; deploy=%s\n", PROTOCOL_VERSION,
                    options.deploy.description().c_str());
        std::printf("Timer=QueryPerformanceCounter; frequency=%lld Hz\n",
#ifdef _WIN32
                    static_cast<long long>(frequency.QuadPart)
#else
                    0LL
#endif
        );
        std::printf("dummy %s:%u -> %s:%u\n", channels[0].local.ip.c_str(),
                    (unsigned)channels[0].local.port, channels[0].peer.ip.c_str(),
                    (unsigned)channels[0].peer.port);
        std::printf("real  %s:%u -> %s:%u\n", channels[1].local.ip.c_str(),
                    (unsigned)channels[1].local.port, channels[1].peer.ip.c_str(),
                    (unsigned)channels[1].peer.port);
        std::printf("virtual %s:%u -> %s:%u\n", channels[2].local.ip.c_str(),
                    (unsigned)channels[2].local.port, channels[2].peer.ip.c_str(),
                    (unsigned)channels[2].peer.port);
        std::printf("window=%lu timeout=%lu ms. Ctrl+C to stop.\n",
                    (unsigned long)options.windowSize, (unsigned long)options.timeoutMs);
        std::printf("udp-connreset=%s (peer down does not stop the middle layer)\n",
                    options.ignoreUdpConnReset ? "ignore" : "report");
        // 统计推送口打不开只关闭统计，不影响转发。
        if (options.statsIntervalMs > 0) {
            if (openStatsSink(&statsSink, options.statsPeer,
                              options.ignoreUdpConnReset)) {
                std::printf("Stats: push to %s:%u every %lu ms.\n",
                            options.statsPeer.ip.c_str(),
                            (unsigned)options.statsPeer.port,
                            (unsigned long)options.statsIntervalMs);
            } else {
                std::fputs("Stats: disabled.\n", stderr);
            }
        } else {
            std::printf("Stats: disabled (--stats-interval-ms=0).\n");
        }

        unsigned char buffer[PACKET_SIZE];
        for (;;) {
            fd_set readSet;
            FD_ZERO(&readSet);
            for (int i = 0; i < 3; ++i) FD_SET(channels[i].sock, &readSet);
#ifdef _WIN32
            const int maxFd = 0;  // Windows select ignores nfds.
#else
            int maxFd = 0;
            for (int i = 0; i < 3; ++i)
                if (channels[i].sock > maxFd) maxFd = channels[i].sock;
#endif
            struct timeval wait;
            wait.tv_sec = 0;
            wait.tv_usec = static_cast<long>(options.timeoutMs * 1000);
            if (wait.tv_usec > 500000) wait.tv_usec = 500000;
            const int ready = select(maxFd + 1, &readSet, NULL, NULL, &wait);
            if (ready < 0) {
                // 被信号/控制台事件打断时重试；其余错误说明套接字不可用，退出。
                const int error = lastSocketError();
#ifdef _WIN32
                if (error == WSAEINTR) continue;
#else
                if (error == EINTR) continue;
#endif
                socketError("select");
                break;
            }

            for (int i = 0; i < 3; ++i) {
                // ready==0 表示 select 超时，此时不能调用阻塞的 recvfrom。
                if (ready <= 0 || !FD_ISSET(channels[i].sock, &readSet)) continue;

#ifdef _WIN32
                LARGE_INTEGER start;
                QueryPerformanceCounter(&start);
#else
                const std::chrono::steady_clock::time_point start =
                    std::chrono::steady_clock::now();
#endif
                sockaddr_in sender = {};
                SocketLength senderLength = sizeof(sender);
                const int received = static_cast<int>(recvfrom(channels[i].sock,
                    reinterpret_cast<char*>(buffer), sizeof(buffer), 0,
                    reinterpret_cast<sockaddr*>(&sender), &senderLength));
                if (received < 0) {
                    const int error = lastSocketError();
                    if (isTransientSocketError(error)) {
                        // 对端没起来或中途消失：只记数，不退出。
                        ++channels[i].recvErrors;
                        recordEvent(&stats, clock, start, i, -1, makeHeader(0, 0, 0),
                                    EV_RECV_ERROR, static_cast<unsigned int>(error),
                                    0, 0, 0.0);
                        if (channels[i].recvErrors == 1)
                            std::printf("%s: recvfrom transient error %d "
                                        "(peer down?); continuing\n",
                                        channels[i].name, error);
                        continue;
                    }
                    socketError("recvfrom");
                    goto done;
                }
                ++channels[i].received;
                if (received != static_cast<int>(PACKET_SIZE)) {
                    std::printf("Format error: %s got %d bytes, expected %lu\n",
                                channels[i].name, received,
                                (unsigned long)PACKET_SIZE);
                    ++formatErrors;
                    ++channels[i].formatErrors;
                    ++channels[i].dropped;
                    // 长度不足 2 B 时读不出网口头，事件里来源/类型/序号留 0。
                    const Header broken = received >= static_cast<int>(HEADER_SIZE)
                        ? readHeader(buffer) : makeHeader(0, 0, 0);
                    recordEvent(&stats, clock, start, i, -1, broken, EV_LENGTH,
                                static_cast<unsigned int>(received), 0, 0, 0.0);
                    continue;
                }

                const Header header = readHeader(buffer);
                // 4.3：一端重启会从 0 重新计数。这里只提示，不自动清空窗口，
                // 因为正常回绕也会出现 2047 -> 0，需按文档先协调复位。
                if (channels[i].hasSequence && header.sequence == 0 &&
                    channels[i].lastSequence > 1024)
                    std::printf("%s: session reset hint (seq %u -> 0)\n",
                                channels[i].name, (unsigned)channels[i].lastSequence);
                channels[i].lastSequence = header.sequence;
                channels[i].hasSequence = true;
                if (!validCombo(header.source, header.type)) {
                    std::printf("Format error: %s reserved combo %u/%u (seq=%u)\n",
                                channels[i].name, (unsigned)header.source,
                                (unsigned)header.type, (unsigned)header.sequence);
                    ++formatErrors;
                    ++channels[i].formatErrors;
                    ++channels[i].dropped;
                    recordEvent(&stats, clock, start, i, -1, header, EV_COMBO,
                                0, 0, 0, 0.0);
                    continue;
                }
                // 2.3：所有接口报文统一校验 CRC；错误包在进入序号窗口前丢弃。
                // 校验通过后只重编 2 B 网口头，75 B 内容区原样转交。
                if (!checkCrc(content(buffer))) {
                    std::printf("Format error: %s CRC error combo=%s/%u seq=%u "
                                "expected=%04X actual=%04X\n",
                                channels[i].name, sourceName(header.source),
                                (unsigned)header.type, (unsigned)header.sequence,
                                crc16ccitt(content(buffer)),
                                readBigEndian16(content(buffer) + CRC_OFFSET));
                    ++formatErrors;
                    ++channels[i].formatErrors;
                    ++channels[i].dropped;
                    ++channels[i].crcErrors;
                    recordEvent(&stats, clock, start, i, -1, header, EV_CRC,
                                0, 0, 0, 0.0);
                    continue;
                }

                WindowResult windowed = channels[i].window.accept(
                    header.sequence, buffer, PACKET_SIZE);
                reportWindow(i, &channels[i], windowed);
                noteWindow(&channels[i], i, windowed, &stats, clock, start, &header);
                if (windowed.duplicate) {
                    ++channels[i].dropped;
                    continue;
                }

                for (std::size_t k = 0; k < windowed.deliver.size(); ++k) {
                    const unsigned char* payload = &windowed.deliver[k][0];
                    const Header h = readHeader(payload);
                    noteType(&channels[i], h);
                    ExitReject reject = REJECT_NONE;
                    const int exit = chooseExit(i, payload, h, &formatErrors,
                                                &channels[i], &options.deploy, &reject);
                    if (exit < 0) {
                        ++channels[i].dropped;
                        recordEvent(&stats, clock, start, i, -1, h, EV_EXIT,
                                    static_cast<unsigned int>(reject), 0, 0, 0.0);
                        continue;
                    }

                    char senderIp[INET_ADDRSTRLEN];
                    const char* senderText = formatIPv4(sender.sin_addr, senderIp);
                    int sendError = 0;
                    const SendResult sent =
                        sendOnChannel(&channels[exit], payload, &sendError);
                    if (sent == SEND_FATAL) {
                        std::fprintf(stderr, "%s: sendto failed: socket error %d\n",
                                     channels[exit].name, sendError);
                        goto done;
                    }
                    if (sent == SEND_TRANSIENT) {
                        // 对端暂时不可达：丢这一包，通道继续工作。
                        ++channels[i].dropped;
                        ++channels[i].sendErrors;
                        recordEvent(&stats, clock, start, i, exit, h, EV_SEND_ERROR,
                                    static_cast<unsigned int>(sendError), 0, 0, 0.0);
                        if (channels[i].sendErrors == 1)
                            std::printf("%s: sendto transient error %d "
                                        "(peer down?); packet dropped\n",
                                        channels[exit].name, sendError);
                        continue;
                    }
                    ++channels[exit].forwarded;

#ifdef _WIN32
                    LARGE_INTEGER finish;
                    QueryPerformanceCounter(&finish);
                    const double localMs = static_cast<double>(finish.QuadPart - start.QuadPart)
                        * 1000.0 / static_cast<double>(frequency.QuadPart);
#else
                    const std::chrono::steady_clock::time_point finish =
                        std::chrono::steady_clock::now();
                    const double localMs =
                        std::chrono::duration<double, std::milli>(finish - start).count();
#endif
                    const double elapsedUs = localMs * 1000.0;
                    channels[i].latency.add(elapsedUs);
                    recordEvent(&stats, clock, start, i, exit, h, EV_OK, 0, 0, 0,
                                elapsedUs);
                    std::printf("Forwarded %s/%s seq=%u from %s:%u -> %s(%s:%u) "
                                "seq=%u; local elapsed=%.6f ms\n",
                                sourceName(h.source), typeName(h.source, h.type),
                                (unsigned)h.sequence, senderText,
                                (unsigned)ntohs(sender.sin_port), channels[exit].name,
                                channels[exit].peer.ip.c_str(),
                                (unsigned)channels[exit].peer.port,
                                static_cast<unsigned>((channels[exit].txSequence - 1) & SEQUENCE_MASK),
                                localMs);
                }

                WindowResult timedOut = channels[i].window.flushTimeout(options.timeoutMs);
                reportWindow(i, &channels[i], timedOut);
                noteWindow(&channels[i], i, timedOut, &stats, clock, start, NULL);
                for (std::size_t k = 0; k < timedOut.deliver.size(); ++k) {
                    const unsigned char* payload = &timedOut.deliver[k][0];
                    const Header h = readHeader(payload);
                    noteType(&channels[i], h);
                    ExitReject reject = REJECT_NONE;
                    const int exit = chooseExit(i, payload, h, &formatErrors,
                                                &channels[i], &options.deploy, &reject);
                    if (exit < 0) {
                        ++channels[i].dropped;
                        recordEvent(&stats, clock, start, i, -1, h, EV_EXIT,
                                    static_cast<unsigned int>(reject), 0, 0, 0.0);
                        continue;
                    }
                    int sendError = 0;
                    const SendResult sent =
                        sendOnChannel(&channels[exit], payload, &sendError);
                    if (sent == SEND_FATAL) {
                        std::fprintf(stderr, "%s: sendto failed: socket error %d\n",
                                     channels[exit].name, sendError);
                        goto done;
                    }
                    if (sent == SEND_TRANSIENT) {
                        ++channels[i].dropped;
                        ++channels[i].sendErrors;
                        recordEvent(&stats, clock, start, i, exit, h, EV_SEND_ERROR,
                                    static_cast<unsigned int>(sendError), 0, 0, 0.0);
                        if (channels[i].sendErrors == 1)
                            std::printf("%s: sendto transient error %d "
                                        "(peer down?); packet dropped\n",
                                        channels[exit].name, sendError);
                        continue;
                    }
                    ++channels[exit].forwarded;
                    ++channels[i].timeoutForwards;
                    // detail=1 表示这是缺号超时后补发的包，耗时不代表转发时延。
                    recordEvent(&stats, clock, start, i, exit, h, EV_OK, 1, 0, 0, 0.0);
                    std::printf("Forwarded (after timeout) %s/%u seq=%u -> %s:%u\n",
                                sourceName(h.source), (unsigned)h.type,
                                (unsigned)h.sequence, channels[exit].peer.ip.c_str(),
                                (unsigned)channels[exit].peer.port);
                }
            }

            if (ready == 0) {
                const TickPoint idle = readTick();
                for (int i = 0; i < 3; ++i) {
                    WindowResult timedOut = channels[i].window.flushTimeout(options.timeoutMs);
                    reportWindow(i, &channels[i], timedOut);
                    noteWindow(&channels[i], i, timedOut, &stats, clock, idle, NULL);
                    for (std::size_t k = 0; k < timedOut.deliver.size(); ++k) {
                        const unsigned char* payload = &timedOut.deliver[k][0];
                        const Header h = readHeader(payload);
                        noteType(&channels[i], h);
                        ExitReject reject = REJECT_NONE;
                        const int exit = chooseExit(i, payload, h, &formatErrors,
                                                    &channels[i], &options.deploy, &reject);
                        if (exit < 0) {
                            ++channels[i].dropped;
                            recordEvent(&stats, clock, idle, i, -1, h, EV_EXIT,
                                        static_cast<unsigned int>(reject), 0, 0, 0.0);
                            continue;
                        }
                        int sendError = 0;
                        const SendResult sent =
                            sendOnChannel(&channels[exit], payload, &sendError);
                        if (sent == SEND_FATAL) {
                            std::fprintf(stderr, "%s: sendto failed: socket error %d\n",
                                         channels[exit].name, sendError);
                            goto done;
                        }
                        if (sent == SEND_TRANSIENT) {
                            ++channels[i].dropped;
                            ++channels[i].sendErrors;
                            recordEvent(&stats, clock, idle, i, exit, h, EV_SEND_ERROR,
                                        static_cast<unsigned int>(sendError), 0, 0, 0.0);
                            if (channels[i].sendErrors == 1)
                                std::printf("%s: sendto transient error %d "
                                            "(peer down?); packet dropped\n",
                                            channels[exit].name, sendError);
                            continue;
                        }
                        ++channels[exit].forwarded;
                        ++channels[i].timeoutForwards;
                        recordEvent(&stats, clock, idle, i, exit, h, EV_OK, 1, 0, 0, 0.0);
                        std::printf("Forwarded (after timeout) %s/%u seq=%u -> %s:%u\n",
                                    sourceName(h.source), (unsigned)h.type,
                                    (unsigned)h.sequence, channels[exit].peer.ip.c_str(),
                                    (unsigned)channels[exit].peer.port);
                    }
                }
            }

            // 定时快照：主循环每轮最多读一次时钟，发送量有上限，
            // 失败只计数，不重试、不阻塞。
            if (statsSink.enabled) {
                const double nowMs = clock.msSinceStart(readTick());
                if (nowMs - stats.lastSnapshotMs >=
                    static_cast<double>(options.statsIntervalMs)) {
                    stats.lastSnapshotMs = nowMs;
                    pushStats(&statsSink, &stats, channels, options, clock,
                              formatErrors);
                }
            }
        }
        result = 0;
    } while (false);

done:
    pushStats(&statsSink, &stats, channels, options, clock, formatErrors);
    std::printf("Format errors=%lu; CRC errors=%lu/%lu/%lu; "
                "received dummy=%lu real=%lu virtual=%lu; "
                "forwarded dummy=%lu real=%lu virtual=%lu; dropped=%lu/%lu/%lu\n",
                formatErrors, channels[0].crcErrors, channels[1].crcErrors,
                channels[2].crcErrors, channels[0].received, channels[1].received,
                channels[2].received, channels[0].forwarded, channels[1].forwarded,
                channels[2].forwarded, channels[0].dropped, channels[1].dropped,
                channels[2].dropped);
    for (int i = 0; i < 3; ++i) {
        std::printf("Stats %s: command=%lu ack=%lu result=%lu node=%lu duplicate=%lu "
                    "resync=%lu gap=%lu missing=%lu timeout_forward=%lu "
                    "recv_error=%lu send_error=%lu "
                    "latency_us n=%lu mean=%.3f min=%.3f max=%.3f\n",
                    channels[i].name, channels[i].commands, channels[i].acks,
                    channels[i].results,
                    channels[i].nodeFrames, channels[i].duplicates,
                    channels[i].resyncs, channels[i].gaps, channels[i].missing,
                    channels[i].timeoutForwards, channels[i].recvErrors,
                    channels[i].sendErrors, channels[i].latency.count,
                    channels[i].latency.meanUs(), channels[i].latency.minUs,
                    channels[i].latency.maxUs);
    }
    std::printf("Stats push: snapshots=%lu sendErrors=%lu encodeErrors=%lu "
                "eventsSent=%lu eventsDropped=%lu eventsPending=%lu\n",
                stats.snapshots, stats.sendErrors, stats.encodeErrors,
                stats.eventsSent, stats.eventsDropped,
                static_cast<unsigned long>(stats.pending));
    if (statsSink.enabled) closeSocket(statsSink.sock);
    for (int i = 0; i < 3; ++i) {
        if (opened[i]) closeSocket(channels[i].sock);
    }
    cleanupSockets();
    return result;
}
