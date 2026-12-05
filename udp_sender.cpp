// 假负载：按 V2.1 联调稿向中间层假负载口下发 77 B 测试指令，
// 并接收节点侧回送的执行回执（100）与最终接收结果（101）。
//   假负载本地 127.0.0.1:51000 -> 中间层假负载口 127.0.0.1:50000
#include "udp_common.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

using namespace midproto;

namespace {

struct Endpoint {
    std::string ip;
    unsigned short port;
    Endpoint(const char* address, unsigned short p) : ip(address), port(p) {}
};

void printUsage(const char* program) {
    std::printf(
        "Usage: %s [options]\n"
        "  --local=IP:PORT    假负载本地端点 (default 127.0.0.1:51000)\n"
        "  --dest=IP:PORT     中间层假负载口 (default 127.0.0.1:50000)\n"
        "  --kind=config|cluster|inject  指令类型 (default config)\n"
        "  --mode=per-node|per-link  config 模式 (default per-node)\n"
        "  --receiver=ID      per-link 的接收节点 R\n"
        "  --all-links=1      per-link 自动下发 R=7..24 共 18 包/306 条链路\n"
        "  --nodes=N          cluster 条数 (default 18，最多 24)\n"
        "  --clusters=N       cluster 个数 (default 3)\n"
        "  --batch=N          配置批次号 / 业务指令号 (default 1)\n"
        "  --count=N          下发包数 (default 1)\n"
        "  --seq-base=N       首包网口序号 (default 0)，多进程接力时用于续号\n"
        "  --interval-ms=N    发包间隔 (default 100)\n"
        "  --src=ID           inject 的业务源节点 ID (default 22)\n"
        "  --dst=ID           inject 的最终目的地址 (default 8)\n"
        "  --side=real|virtual   inject 的执行侧 B0 (default virtual)\n"
        "  --timeout-ms=N     等待回执上限 (default 2500)\n"
        "  --version          打印协议版本后退出\n", program);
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

bool parseNumber(const std::string& text, unsigned long* value) {
    char* end = NULL;
    const unsigned long parsed = std::strtoul(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0') return false;
    *value = parsed;
    return true;
}

// 3.1 一次下发 18 个虚拟节点的 SNR 与基础时延（按节点默认模式）。
// 记录档位沿用 5.1 的例子：SNR 第 5 档、时延第 18 档，两项有效且预设可用。
void buildConfig(unsigned char* packet, unsigned short batch, unsigned short sequence) {
    std::memset(packet, 0, PACKET_SIZE);
    unsigned char* p = content(packet);
    p[0] = SIDE_VIRTUAL;             // B0 执行侧：虚拟侧
    writeBigEndian16(p + 1, batch);  // B1~B2 配置批次号
    p[3] = 0x00;                     // B3 按节点默认配置
    p[4] = 0x00;                     // B4 节点模式留 0
    p[5] = 18;                       // B5 记录数 N
    for (int i = 0; i < 18; ++i) {
        unsigned char* record = p + 6 + 3 * i;
        record[0] = static_cast<unsigned char>(7 + i);  // 虚拟节点 ID 7~24
        record[1] = 0xB4;  // SNR 档 5 + 有效 + 时延高 4 bit (0100)
        // 5.1 样例：10 号节点接收丢包率 15%（档 5），其余 0 %。
        record[2] = (7 + i == 10) ? 0xB3 : 0xB0;
    }
    writeCrc(p);
    writeHeader(packet, SOURCE_DUMMY, TYPE_OAM, sequence);
}

// 3.3 逐链路模式：B3=01，B4 指定接收节点 R，B5 为发送节点数 N，
// 每条记录填发送节点 T，方向恒为 T→R。18 个虚拟节点时 N=17（排除自身）。
void buildLinkConfig(unsigned char* packet, unsigned short batch,
                     unsigned char receiver, unsigned short sequence) {
    std::memset(packet, 0, PACKET_SIZE);
    unsigned char* p = content(packet);
    p[0] = SIDE_VIRTUAL;
    writeBigEndian16(p + 1, batch);
    p[3] = 0x01;
    p[4] = receiver;
    unsigned char count = 0;
    // 3.3：单包最多 22 条记录（B6~B71），18 个虚拟节点时每行 17 条。
    for (unsigned int id = 7; id <= 24 && count < 22; ++id) {
        if (static_cast<unsigned char>(id) == receiver) continue;
        unsigned char* record = p + 6 + 3 * count;
        record[0] = static_cast<unsigned char>(id);
        record[1] = 0xB4;
        record[2] = 0xB0;
        ++count;
    }
    p[5] = count;
    writeCrc(p);
    writeHeader(packet, SOURCE_DUMMY, TYPE_OAM, sequence);
}

// 3.4 分簇配置 00/001：B0 执行侧，B1~B2 指令号，B3 条数 N，
// B4 起每条 2 B：节点 ID + (簇 ID << 4 | 角色)。
// 5.5 校验样本：节点 7～24 连续六个一簇，编入 B/C/D（簇 1～3），均为普通成员。
void buildCluster(unsigned char* packet, unsigned short commandId,
                  unsigned short sequence, unsigned char nodeCount,
                  unsigned char clusterCount) {
    std::memset(packet, 0, PACKET_SIZE);
    unsigned char* p = content(packet);
    p[0] = SIDE_VIRTUAL;
    writeBigEndian16(p + 1, commandId);
    p[3] = nodeCount;
    if (clusterCount == 0) clusterCount = 1;
    const unsigned int perCluster =
        (static_cast<unsigned int>(nodeCount) + clusterCount - 1) / clusterCount;
    for (unsigned int i = 0; i < nodeCount; ++i) {
        const unsigned char cluster =
            static_cast<unsigned char>(i / perCluster + 1);
        p[4 + 2 * i] = static_cast<unsigned char>(7 + i);
        p[5 + 2 * i] = static_cast<unsigned char>((cluster << 4) | ROLE_MEMBER);
    }
    writeCrc(p);
    writeHeader(packet, SOURCE_DUMMY, TYPE_NETWORK, sequence);
}

// 3.4 净业务注入：B0 执行侧、B1~B2 指令号、B3 源 ID、B4 目的、
// B5 净业务长度 L=0x3A，B6~B63 为 58 B 原始字节，B64~B72 填 0。
// 5.2 样例净业务：40 个 41 + A1..B0 + 42 00。
void buildInject(unsigned char* packet, unsigned short commandId,
                 unsigned char sourceId, unsigned char destinationId,
                 unsigned char side, unsigned short sequence) {
    std::memset(packet, 0, PACKET_SIZE);
    unsigned char* p = content(packet);
    p[0] = side;
    writeBigEndian16(p + 1, commandId);
    p[3] = sourceId;
    p[4] = destinationId;
    p[5] = PAYLOAD_LENGTH;
    for (unsigned int i = 0; i < 40; ++i) p[6 + i] = 0x41;
    for (unsigned int i = 0; i < 16; ++i) p[46 + i] = static_cast<unsigned char>(0xA1 + i);
    p[62] = 0x42;
    p[63] = 0x00;
    writeCrc(p);
    writeHeader(packet, SOURCE_DUMMY, TYPE_INJECT, sequence);
}

struct InjectionState {
    unsigned short commandId;
    unsigned char sourceId;
    unsigned short flowSequence;
    bool ackReceived;
    bool resultReceived;
    InjectionState()
        : commandId(0), sourceId(0), flowSequence(0),
          ackReceived(false), resultReceived(false) {}
};

struct PendingResult {
    unsigned char sourceId;
    unsigned short flowSequence;
    unsigned char packet[PACKET_SIZE];  // 保存完整 101，供 ACK 到达后比对
    PendingResult() : sourceId(0), flowSequence(0) {
        std::memset(packet, 0, sizeof(packet));
    }
};

typedef std::pair<unsigned char, unsigned short> FlowKey;

void reportAck(const unsigned char* payload) {
    const unsigned char* p = content(payload);
    static const char* statusText[] = {"success", "parameter error", "unsupported",
                                       "incomplete or conflicting"};
    const unsigned char status = p[4];
    std::printf("ACK source=%s side=0x%02X batch/cmd=%u request=%u(%s) status=%u(%s) "
                "records=%u",
                sourceName(payload[0] >> 6), (unsigned)p[0],
                (unsigned)readBigEndian16(p + 1), (unsigned)p[3],
                requestTypeName(p[3]), (unsigned)status,
                status < 4 ? statusText[status] : "unknown",
                (unsigned)readBigEndian16(p + 5));
    // 5.3：成功业务受理时 B7 为源 ID、B8~B9 为源业务序号。
    if (p[3] == 3 && status == 0)
        std::printf(" src=%u flow-seq=%u", (unsigned)p[7],
                    (unsigned)readBigEndian16(p + 8));
    std::putchar('\n');
}

void compareResult(unsigned short commandId, const std::vector<unsigned char>& expected,
                   const unsigned char* payload,
                   std::map<unsigned short, InjectionState>* states) {
    const unsigned char* p = content(payload);
    const unsigned int length = p[6];
    (*states)[commandId].resultReceived = true;
    if (length != expected.size()) {
        std::printf("MISMATCH cmd=%u length=%u expected=%lu\n", (unsigned)commandId,
                    length, (unsigned long)expected.size());
        return;
    }
    for (std::size_t i = 0; i < expected.size(); ++i) {
        if (p[7 + i] != expected[i]) {
            std::printf("MISMATCH cmd=%u offset=%lu expected=%02X actual=%02X\n",
                        (unsigned)commandId, (unsigned long)i,
                        (unsigned)expected[i], (unsigned)p[7 + i]);
            return;
        }
    }
    std::printf("MATCH cmd=%u src=%u flow-seq=%u length=%u bytes=PASS\n",
                (unsigned)commandId, (unsigned)p[1], (unsigned)readBigEndian16(p + 4),
                length);
}

void handleAck(const unsigned char* payload,
               std::map<unsigned short, InjectionState>* states,
               std::map<FlowKey, unsigned short>* flowToCommand,
               std::vector<PendingResult>* pending,
               const std::map<unsigned short, std::vector<unsigned char> >& expected) {
    reportAck(payload);
    const unsigned char* p = content(payload);
    const unsigned short commandId = readBigEndian16(p + 1);
    if (p[3] != 3 || p[4] != 0) return;
    const unsigned char sourceId = p[7];
    const unsigned short flowSequence = readBigEndian16(p + 8);
    InjectionState& state = (*states)[commandId];
    state.commandId = commandId;
    state.sourceId = sourceId;
    state.flowSequence = flowSequence;
    state.ackReceived = true;
    (*flowToCommand)[FlowKey(sourceId, flowSequence)] = commandId;

    // 5.3：允许结果先于回执到达，此时缓存的结果按刚建立的映射补做比对。
    for (std::vector<PendingResult>::iterator it = pending->begin();
         it != pending->end();) {
        if (it->sourceId == sourceId && it->flowSequence == flowSequence) {
            std::map<unsigned short, std::vector<unsigned char> >::const_iterator e =
                expected.find(commandId);
            if (e != expected.end())
                compareResult(commandId, e->second, it->packet, states);
            it = pending->erase(it);
        } else {
            ++it;
        }
    }
}

void handleResult(const unsigned char* payload,
                  std::map<unsigned short, InjectionState>* states,
                  std::map<FlowKey, unsigned short>* flowToCommand,
                  std::vector<PendingResult>* pending,
                  const std::map<unsigned short, std::vector<unsigned char> >& expected) {
    const unsigned char* p = content(payload);
    const unsigned char sourceId = p[1];
    const unsigned short flowSequence = readBigEndian16(p + 4);
    const unsigned int length = p[6];
    std::printf("RESULT source=%s original-src=%u actual-receiver=%u final-dst=%u "
                "flow-seq=%u length=%u payload=",
                sourceName(payload[0] >> 6), (unsigned)sourceId, (unsigned)p[2],
                (unsigned)p[3], (unsigned)flowSequence, length);
    for (unsigned int i = 0; i < length && i < PAYLOAD_SIZE; ++i)
        std::printf("%02X", p[7 + i]);
    std::putchar('\n');

    const FlowKey key(sourceId, flowSequence);
    std::map<FlowKey, unsigned short>::const_iterator found = flowToCommand->find(key);
    if (found == flowToCommand->end()) {
        PendingResult buffered;
        buffered.sourceId = sourceId;
        buffered.flowSequence = flowSequence;
        std::memcpy(buffered.packet, payload, PACKET_SIZE);
        pending->push_back(buffered);
        std::puts("RESULT buffered (ACK pending)");
        return;
    }
    std::map<unsigned short, std::vector<unsigned char> >::const_iterator e =
        expected.find(found->second);
    if (e == expected.end()) {
        std::printf("UNEXPECTED RESULT cmd=%u (no expected payload)\n",
                    (unsigned)found->second);
        return;
    }
    compareResult(found->second, e->second, payload, states);
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, NULL, _IONBF, 0);
    Endpoint local("127.0.0.1", DUMMY_PEER_PORT);
    Endpoint destination("127.0.0.1", DUMMY_LISTEN_PORT);
    enum CommandKind { KIND_CONFIG, KIND_CLUSTER, KIND_INJECT } kind = KIND_CONFIG;
    bool perLink = false;
    bool allLinks = false;
    unsigned char receiver = 0;
    unsigned long nodeCount = 18;
    unsigned long clusterCount = 3;
    unsigned long batch = 1;
    unsigned long count = 1;
    unsigned long intervalMs = 100;
    unsigned long seqBase = 0;
    unsigned long sourceId = 22;
    unsigned long destinationId = 8;
    unsigned char injectSide = SIDE_VIRTUAL;
    unsigned long timeoutMs = 2500;

    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]);
            return 0;
        }
        if (arg == "--version") {
            std::printf("Dummy protocol version: %s\n", PROTOCOL_VERSION);
            return 0;
        }
        const std::size_t equals = arg.find('=');
        if (equals == std::string::npos) {
            std::fprintf(stderr, "Bad argument: %s\n", arg.c_str());
            return 1;
        }
        const std::string key = arg.substr(0, equals);
        const std::string value = arg.substr(equals + 1);
        if (key == "--local" || key == "--dest") {
            Endpoint parsed("", 0);
            if (!splitEndpoint(value, &parsed)) return 1;
            if (key == "--local") local = parsed; else destination = parsed;
        } else if (key == "--kind") {
            if (value == "config") kind = KIND_CONFIG;
            else if (value == "cluster") kind = KIND_CLUSTER;
            else if (value == "inject") kind = KIND_INJECT;
            else return 1;
        } else if (key == "--mode") {
            if (value == "per-node") perLink = false;
            else if (value == "per-link") perLink = true;
            else return 1;
        } else if (key == "--all-links") {
            allLinks = value == "1" || value == "true";
        } else if (key == "--receiver") {
            unsigned long parsed = 0;
            if (!parseNumber(value, &parsed) || parsed == 0 || parsed > 255) return 1;
            receiver = static_cast<unsigned char>(parsed);
        } else if (key == "--nodes") {
            if (!parseNumber(value, &nodeCount) || nodeCount < 1 || nodeCount > 24) return 1;
        } else if (key == "--clusters") {
            if (!parseNumber(value, &clusterCount) || clusterCount < 1 || clusterCount > 4) return 1;
        } else if (key == "--batch") {
            if (!parseNumber(value, &batch) || batch > 65535) return 1;
        } else if (key == "--count") {
            if (!parseNumber(value, &count) || count < 1 || count > 10000) return 1;
        } else if (key == "--seq-base") {
            if (!parseNumber(value, &seqBase) || seqBase > SEQUENCE_MASK) return 1;
        } else if (key == "--interval-ms") {
            if (!parseNumber(value, &intervalMs)) return 1;
        } else if (key == "--src") {
            if (!parseNumber(value, &sourceId) || sourceId > 255) return 1;
        } else if (key == "--dst") {
            if (!parseNumber(value, &destinationId) || destinationId > 255) return 1;
        } else if (key == "--side") {
            if (value == "real") injectSide = SIDE_REAL;
            else if (value == "virtual") injectSide = SIDE_VIRTUAL;
            else return 1;
        } else if (key == "--timeout-ms") {
            if (!parseNumber(value, &timeoutMs)) return 1;
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", key.c_str());
            return 1;
        }
    }

    if (!initSockets()) return 1;
    SocketHandle s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_UDP_SOCKET) {
        socketError("socket");
        cleanupSockets();
        return 1;
    }

    sockaddr_in localAddress = {};
    localAddress.sin_family = AF_INET;
    localAddress.sin_port = htons(local.port);
    if (!parseIPv4(local.ip.c_str(), &localAddress.sin_addr) ||
        bind(s, reinterpret_cast<const sockaddr*>(&localAddress), sizeof(localAddress)) < 0) {
        std::fprintf(stderr, "Cannot bind dummy endpoint %s:%u.\n",
                     local.ip.c_str(), (unsigned)local.port);
        socketError("bind");
        closeSocket(s);
        cleanupSockets();
        return 1;
    }

    sockaddr_in target = {};
    target.sin_family = AF_INET;
    target.sin_port = htons(destination.port);
    if (!parseIPv4(destination.ip.c_str(), &target.sin_addr)) {
        std::fputs("Invalid --dest IP.\n", stderr);
        closeSocket(s);
        cleanupSockets();
        return 1;
    }

    std::printf("Protocol version=%s\n", PROTOCOL_VERSION);
    std::printf("Dummy %s:%u -> middle %s:%u; kind=%s count=%lu batch=%lu\n",
                local.ip.c_str(), (unsigned)local.port,
                destination.ip.c_str(), (unsigned)destination.port,
                kind == KIND_INJECT ? "inject" :
                (kind == KIND_CLUSTER ? "cluster" : (perLink ? "per-link" : "config")),
                count, batch);

    unsigned long packets = count;
    if (kind == KIND_CONFIG && perLink && allLinks) packets = 18;
    std::map<unsigned short, std::vector<unsigned char> > expected;
    std::map<unsigned short, InjectionState> states;

    unsigned char packet[PACKET_SIZE];
    for (unsigned long i = 0; i < packets; ++i) {
        const unsigned short sequence =
            static_cast<unsigned short>((seqBase + i) & SEQUENCE_MASK);
        const unsigned short id = static_cast<unsigned short>((batch + i) & 0xffff);
        unsigned char type = TYPE_OAM;
        if (kind == KIND_INJECT) {
            type = TYPE_INJECT;
            buildInject(packet, id, static_cast<unsigned char>(sourceId),
                        static_cast<unsigned char>(destinationId), injectSide, sequence);
            expected[id].assign(content(packet) + 6, content(packet) + 6 + PAYLOAD_SIZE);
            states[id].commandId = id;  // 无回执时也要能报告“未取得交付结果”
        } else if (kind == KIND_CLUSTER) {
            type = TYPE_NETWORK;
            buildCluster(packet, id, sequence, static_cast<unsigned char>(nodeCount),
                         static_cast<unsigned char>(clusterCount));
        } else if (perLink) {
            const unsigned char r = allLinks ? static_cast<unsigned char>(7 + i) : receiver;
            if (r == 0) {
                std::fputs("--receiver is required for per-link mode\n", stderr);
                closeSocket(s);
                cleanupSockets();
                return 1;
            }
            buildLinkConfig(packet, allLinks ? static_cast<unsigned short>(batch) : id,
                            r, sequence);
        } else {
            buildConfig(packet, id, sequence);
        }
        const int sent = static_cast<int>(sendto(s, reinterpret_cast<char*>(packet),
            PACKET_SIZE, 0, reinterpret_cast<const sockaddr*>(&target), sizeof(target)));
        if (sent != static_cast<int>(PACKET_SIZE)) {
            if (sent < 0) socketError("sendto");
            closeSocket(s);
            cleanupSockets();
            return 1;
        }
        std::printf("Sent %lu/%lu %s/%u seq=%u id=%u", i + 1, packets,
                    sourceName(SOURCE_DUMMY), (unsigned)type,
                    (unsigned)sequence, (unsigned)id);
        if (kind == KIND_CONFIG && perLink)
            std::printf(" receiver=%u senders=%u",
                        (unsigned)(allLinks ? 7 + i : receiver),
                        (unsigned)content(packet)[5]);
        std::putchar('\n');
        if (i + 1 < packets)
            std::this_thread::sleep_for(std::chrono::milliseconds(intervalMs));
    }

    // 回执和结果从中间层假负载口回到本端点，按超时窗口收取。
    const unsigned long perPacket = kind == KIND_INJECT ? 2 : 1;
    const unsigned long expectedResponses = packets * perPacket;
    unsigned long received = 0;
    std::map<FlowKey, unsigned short> flowToCommand;
    std::vector<PendingResult> pending;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        const std::chrono::milliseconds remaining = std::chrono::duration_cast<
            std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0 || received >= expectedResponses) break;
#ifdef _WIN32
        DWORD tv = static_cast<DWORD>(remaining.count());
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
        struct timeval tv;
        tv.tv_sec = static_cast<long>(remaining.count() / 1000);
        tv.tv_usec = static_cast<long>((remaining.count() % 1000) * 1000);
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
        sockaddr_in from = {};
        SocketLength fromLength = sizeof(from);
        const int length = static_cast<int>(recvfrom(s, reinterpret_cast<char*>(packet),
            sizeof(packet), 0, reinterpret_cast<sockaddr*>(&from), &fromLength));
        if (length < 0) break;
        ++received;
        if (length != static_cast<int>(PACKET_SIZE)) {
            std::printf("Ignore %d-byte response (expected %lu)\n", length,
                        (unsigned long)PACKET_SIZE);
            continue;
        }
        const Header header = readHeader(packet);
        if (!validCombo(header.source, header.type)) {
            std::printf("Ignore invalid response combo %u/%u\n", (unsigned)header.source,
                        (unsigned)header.type);
            continue;
        }
        if (!checkCrc(content(packet))) {
            std::printf("Ignore CRC error response combo=%s/%u seq=%u expected=%04X actual=%04X\n",
                        sourceName(header.source), (unsigned)header.type,
                        (unsigned)header.sequence, crc16ccitt(content(packet)),
                        readBigEndian16(content(packet) + CRC_OFFSET));
            continue;
        }
        char fromIp[INET_ADDRSTRLEN];
        std::printf("From %s:%u combo=%s/%u seq=%u: ",
                    formatIPv4(from.sin_addr, fromIp), (unsigned)ntohs(from.sin_port),
                    sourceName(header.source), (unsigned)header.type,
                    (unsigned)header.sequence);
        if (header.type == TYPE_ACK)
            handleAck(packet, &states, &flowToCommand, &pending, expected);
        else if (header.type == TYPE_RESULT)
            handleResult(packet, &states, &flowToCommand, &pending, expected);
        else std::puts("unexpected type");
    }

    // 5.3：未获最终节点回报时明确报告，而不是静默结束。
    for (std::map<unsigned short, InjectionState>::const_iterator it = states.begin();
         it != states.end(); ++it) {
        if (!it->second.resultReceived)
            std::printf("INCOMPLETE cmd=%u: 未取得交付结果 (ack=%s)\n",
                        (unsigned)it->first, it->second.ackReceived ? "yes" : "no");
    }
    std::printf("Responses: %lu/%lu\n", received, expectedResponses);
    closeSocket(s);
    cleanupSockets();
    return 0;
}
