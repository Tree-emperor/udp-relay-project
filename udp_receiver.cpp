// 节点侧对端模拟：按 V2.1 联调稿接收中间层转交的 77 B 报文，
// 对配置类回 100 执行回执，对净业务注入回 100 受理回执 + 101 最终接收结果。
// 默认作为虚拟侧 OMNeT++ 接入对端：127.0.0.1:51002（中间层虚拟口 50002）。
#include "udp_common.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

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
        "  --side=virtual|real     节点侧来源 (default virtual)\n"
        "  --local=IP:PORT         本端点     (default 127.0.0.1:51002)\n"
        "  --peer=IP:PORT          中间层侧   (default 127.0.0.1:50002)\n"
        "  --quiet-ms=N            静默多久后退出 (default 3600000，即 1 小时)\n"
        "  --expect-nodes=N        分簇表应收到的条数 (default 18)\n"
        "  --seq-base=N            首包网口序号 (default 0)，多进程接力时用于续号\n"
        "  --result-first=1        先发 101 再发 100，验证假负载的结果缓存\n"
        "  --version               打印协议版本后退出\n"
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

// 5.3 执行回执。B0 报告侧、B1~B2 原指令号/批次号、B3 原请求类型（1/2/3）、
// B4 状态、B5~B6 生效记录数。业务受理时 B7 源 ID、B8~B9 业务序号，记录数 0。
void buildAck(unsigned char* packet, unsigned char side, unsigned short identifier,
              unsigned char requestType, unsigned char status,
              unsigned short records, unsigned char sourceId,
              unsigned short flowSequence, unsigned short sequence) {
    std::memset(packet, 0, PACKET_SIZE);
    unsigned char* p = content(packet);
    p[0] = side;
    writeBigEndian16(p + 1, identifier);
    p[3] = requestType;
    p[4] = status;
    writeBigEndian16(p + 5, records);
    if (requestType == 3 && status == 0) {
        p[7] = sourceId;
        writeBigEndian16(p + 8, flowSequence);
    }
    writeCrc(p);
    writeHeader(packet, side, TYPE_ACK, sequence);
}

// 5.3 最终接收结果。B0 报告侧、B1 原始源 ID、B2 实际接收节点 ID、
// B3 最终目的地址、B4~B5 业务序号、B6 实际净业务长度、B7 起写实际净业务。
void buildResult(unsigned char* packet, unsigned char side,
                 const unsigned char* request, unsigned short flowSequence,
                 unsigned short sequence) {
    const unsigned char* source = content(request);
    // 本版净业务固定 0x3A；非法长度在调用方已回状态 1，这里再夹一次防止越界。
    const unsigned int length = source[5] < PAYLOAD_SIZE ?
                                source[5] : static_cast<unsigned int>(PAYLOAD_SIZE);
    std::memset(packet, 0, PACKET_SIZE);
    unsigned char* p = content(packet);
    p[0] = side;
    p[1] = source[3];                 // 原始源 ID
    p[2] = source[4];                 // 实际接收节点 ID（模拟按目的交付）
    p[3] = source[4];                 // 最终目的地址
    writeBigEndian16(p + 4, flowSequence);
    p[6] = static_cast<unsigned char>(length);
    std::memcpy(p + 7, source + 6, length);
    writeCrc(p);
    writeHeader(packet, side, TYPE_RESULT, sequence);
}

// 3.3 逐链路全表：按批次号收集 18 个接收节点，每个列出其余 17 个发送节点。
struct LinkBatchState {
    std::map<unsigned char, std::set<unsigned char> > receivers;
    bool complete(unsigned char expectedReceivers) const {
        return receivers.size() == expectedReceivers;
    }
};

bool parseLinkRows(const unsigned char* request, unsigned char receiver,
                   std::set<unsigned char>* senders) {
    if (receiver < 7 || receiver > 24) return false;
    const unsigned char count = request[5];
    if (count < 1 || count > 22) return false;
    for (unsigned int i = 0; i < count; ++i) {
        const unsigned char id = request[6 + 3 * i];
        if (id < 7 || id > 24 || id == receiver) return false;
        // 3.2：逐链路模式下 D 的低 3 bit 必须为 000。
        if ((request[8 + 3 * i] & 0x07) != 0) return false;
        if (!senders->insert(id).second) return false;
    }
    return true;
}

bool sendResult(SocketHandle sock, const sockaddr_in& middle,
                const unsigned char* request, unsigned char side,
                const char* sideName, unsigned short flowSequence,
                unsigned short* txSequence) {
    unsigned char response[PACKET_SIZE];
    buildResult(response, side, request, flowSequence, (*txSequence)++);
    if (sendto(sock, reinterpret_cast<const char*>(response), PACKET_SIZE, 0,
               reinterpret_cast<const sockaddr*>(&middle), sizeof(middle)) !=
        static_cast<int>(PACKET_SIZE)) {
        socketError("sendto result");
        return false;
    }
    std::printf("[%s] sent RESULT combo=%u/%u seq=%u flow-seq=%u\n",
                sideName, (unsigned)side, (unsigned)TYPE_RESULT,
                (unsigned)((*txSequence - 1) & SEQUENCE_MASK), (unsigned)flowSequence);
    return true;
}

void printRequest(const char* sideName, const Header& header,
                  const unsigned char* payload) {
    const unsigned char* p = content(payload);
    std::printf("[%s] received combo=%s/%u seq=%u id=%u side=0x%02X: ",
                sideName, sourceName(header.source), (unsigned)header.type,
                (unsigned)header.sequence, (unsigned)readBigEndian16(p + 1),
                (unsigned)p[0]);
    if (header.type == TYPE_OAM) {
        std::printf("mode=0x%02X records=%u\n", (unsigned)p[3], (unsigned)p[5]);
    } else if (header.type == TYPE_NETWORK) {
        std::printf("records=%u\n", (unsigned)p[3]);
    } else if (header.type == TYPE_INJECT) {
        std::printf("src=%u dst=%u length=%u first=%02X last=%02X\n",
                    (unsigned)p[3], (unsigned)p[4], (unsigned)p[5],
                    (unsigned)p[6], (unsigned)p[5] ? (unsigned)p[6 + p[5] - 1] : 0);
    } else {
        std::putchar('\n');
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, NULL, _IONBF, 0);
    bool virtualSide = true;
    Endpoint local("127.0.0.1", VIRTUAL_PEER_PORT);
    Endpoint peer("127.0.0.1", VIRTUAL_LISTEN_PORT);
    // 默认 1 小时：联调时节点需常驻，避免 2 秒无流量就退出导致后续轮次无回执。
    unsigned long quietMs = 3600000;
    unsigned long expectNodes = 18;
    unsigned long seqBase = 0;
    bool resultFirst = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]);
            return 0;
        }
        if (arg == "--version") {
            std::printf("Node simulator protocol version: %s\n", PROTOCOL_VERSION);
            return 0;
        }
        const std::size_t equals = arg.find('=');
        if (equals == std::string::npos) {
            std::fprintf(stderr, "Bad argument: %s\n", arg.c_str());
            return 1;
        }
        const std::string key = arg.substr(0, equals);
        const std::string value = arg.substr(equals + 1);
        if (key == "--side") {
            if (value == "virtual") virtualSide = true;
            else if (value == "real") virtualSide = false;
            else return 1;
        } else if (key == "--local" || key == "--peer") {
            Endpoint parsed("", 0);
            if (!splitEndpoint(value, &parsed)) return 1;
            if (key == "--local") local = parsed; else peer = parsed;
        } else if (key == "--quiet-ms") {
            char* end = NULL;
            const unsigned long parsed = std::strtoul(value.c_str(), &end, 10);
            if (end == value.c_str() || *end != '\0') return 1;
            quietMs = parsed;
        } else if (key == "--expect-nodes") {
            char* end = NULL;
            const unsigned long parsed = std::strtoul(value.c_str(), &end, 10);
            if (end == value.c_str() || *end != '\0' || parsed < 1 || parsed > 24) return 1;
            expectNodes = parsed;
        } else if (key == "--seq-base") {
            char* end = NULL;
            const unsigned long parsed = std::strtoul(value.c_str(), &end, 10);
            if (end == value.c_str() || *end != '\0' || parsed > SEQUENCE_MASK) return 1;
            seqBase = parsed;
        } else if (key == "--result-first") {
            resultFirst = value == "1" || value == "true";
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
        std::fprintf(stderr, "Cannot bind node endpoint %s:%u.\n",
                     local.ip.c_str(), (unsigned)local.port);
        socketError("bind");
        closeSocket(s);
        cleanupSockets();
        return 1;
    }

    sockaddr_in middle = {};
    middle.sin_family = AF_INET;
    middle.sin_port = htons(peer.port);
    if (!parseIPv4(peer.ip.c_str(), &middle.sin_addr)) {
        std::fputs("Invalid --peer IP.\n", stderr);
        closeSocket(s);
        cleanupSockets();
        return 1;
    }

#ifdef _WIN32
    DWORD tv = 500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 500000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

    const unsigned char side = virtualSide ? SOURCE_VIRTUAL : SOURCE_REAL;
    const char* sideName = virtualSide ? "virtual" : "real";
    std::printf("Protocol version=%s\n", PROTOCOL_VERSION);
    std::printf("Node simulator (%s) %s:%u <- middle %s:%u. Ctrl+C to stop.\n",
                sideName, local.ip.c_str(), (unsigned)local.port,
                peer.ip.c_str(), (unsigned)peer.port);

    unsigned char packet[PACKET_SIZE];
    unsigned char response[PACKET_SIZE];
    // 文档 4.3：同一绑定端点、每个方向共用一套序号，回执与结果均计数。
    unsigned short txSequence = static_cast<unsigned short>(seqBase);
    unsigned long received = 0;
    unsigned long quietTimeouts = 0;
    unsigned short flowSequence = 100;
    std::map<unsigned short, LinkBatchState> linkBatches;
    for (;;) {
        sockaddr_in sender = {};
        SocketLength senderLength = sizeof(sender);
        const int length = static_cast<int>(recvfrom(s, reinterpret_cast<char*>(packet),
            sizeof(packet), 0, reinterpret_cast<sockaddr*>(&sender), &senderLength));
        if (length < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAETIMEDOUT) {
#else
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
#endif
                if (received > 0 && ++quietTimeouts * 500 >= quietMs) break;
                continue;
            }
            socketError("recvfrom");
            break;
        }
        quietTimeouts = 0;
        if (length != static_cast<int>(PACKET_SIZE)) {
            std::printf("Ignore %d-byte packet (expected %lu)\n", length,
                        (unsigned long)PACKET_SIZE);
            continue;
        }
        const Header header = readHeader(packet);
        if (!validCombo(header.source, header.type)) {
            std::printf("Ignore invalid combo %u/%u\n", (unsigned)header.source,
                        (unsigned)header.type);
            continue;
        }
        // 2.3：CRC 错误只记日志并丢弃，不执行、不生成成功回执。
        if (!checkCrc(content(packet))) {
            std::printf("Ignore CRC error combo=%s/%u seq=%u expected=%04X actual=%04X\n",
                        sourceName(header.source), (unsigned)header.type,
                        (unsigned)header.sequence, crc16ccitt(content(packet)),
                        readBigEndian16(content(packet) + CRC_OFFSET));
            continue;
        }
        ++received;
        printRequest(sideName, header, packet);

        // 只处理假负载下发的三类指令；节点侧转交过来的项目报文不在这里回执。
        if (header.source != SOURCE_DUMMY) continue;
        const unsigned char* request = content(packet);
        unsigned char requestType = 0;
        if (header.type == TYPE_NETWORK) requestType = 1;
        else if (header.type == TYPE_OAM) requestType = 2;
        else if (header.type == TYPE_INJECT) requestType = 3;
        else continue;

        const unsigned short identifier = readBigEndian16(request + 1);
        unsigned char status = 0;
        unsigned short records = 0;
        unsigned char injectedSource = 0;

        if (requestType == 1) {
            // 3.4 分簇表：解析字段合法性；条数不足按“配置不完整”回报。
            ClusterTable table;
            const unsigned char count = request[3];
            if (!table.parse(request, count, 24)) {
                status = 1;
            } else if (count < expectNodes) {
                status = 3;
                std::printf("[%s] cluster batch=%u incomplete rows=%u/%lu\n",
                            sideName, (unsigned)identifier, (unsigned)count, expectNodes);
            } else {
                records = count;
                std::printf("[%s] cluster batch=%u table=%s\n", sideName,
                            (unsigned)identifier, table.description().c_str());
            }
        } else if (requestType == 2) {
            const unsigned char mode = request[3];
            const unsigned char count = request[5];
            if (mode == 0x01) {
                // 3.3 逐链路：按批次收集 18 个接收节点，每个 17 条且互异。
                const unsigned char receiver = request[4];
                std::set<unsigned char> senders;
                if (!parseLinkRows(request, receiver, &senders)) {
                    status = 1;
                } else {
                    LinkBatchState& batch = linkBatches[identifier];
                    std::map<unsigned char, std::set<unsigned char> >::iterator it =
                        batch.receivers.find(receiver);
                    if (it != batch.receivers.end() && it->second != senders) {
                        status = 3;  // 同一接收节点出现冲突行
                    } else {
                        batch.receivers[receiver] = senders;
                        if (batch.complete(static_cast<unsigned char>(expectNodes))) {
                            records = static_cast<unsigned short>(
                                expectNodes * (expectNodes - 1));
                            std::printf("[%s] link batch=%u complete receivers=%lu rows=%u\n",
                                        sideName, (unsigned)identifier,
                                        (unsigned long)batch.receivers.size(), records);
                        } else {
                            status = 3;
                        }
                    }
                }
            } else {
                // 3.2：按节点模式的丢包档 110/111 预留，整批参数错误。
                bool reservedLoss = false;
                for (unsigned int i = 0; i < count; ++i)
                    if ((request[8 + 3 * i] & 0x07) > 5) reservedLoss = true;
                if (reservedLoss) status = 1;
                else if (count < expectNodes) status = 3;
                else records = count;
            }
        } else if (requestType == 3) {
            injectedSource = request[3];
            // 3.4：本版净业务固定 58 B；长度不符回参数错误且不生成结果。
            if (request[5] != PAYLOAD_LENGTH) {
                status = 1;
                std::printf("[%s] inject batch=%u invalid length=0x%02X\n",
                            sideName, (unsigned)identifier, (unsigned)request[5]);
            }
        }

        // 5.3：结果允许先于回执到达；默认仍按先 ACK 再 RESULT 发送。
        const bool withResult = requestType == 3 && status == 0;
        if (withResult && resultFirst &&
            !sendResult(s, middle, packet, side, sideName, flowSequence, &txSequence))
            break;

        buildAck(response, side, identifier, requestType, status, records,
                 injectedSource, flowSequence, txSequence++);
        if (sendto(s, reinterpret_cast<char*>(response), PACKET_SIZE, 0,
                   reinterpret_cast<const sockaddr*>(&middle), sizeof(middle)) !=
            static_cast<int>(PACKET_SIZE)) {
            socketError("sendto ack");
            break;
        }
        std::printf("[%s] sent ACK combo=%u/%u id=%u req=%u status=%u records=%u seq=%u\n",
                    sideName, (unsigned)side, (unsigned)TYPE_ACK, (unsigned)identifier,
                    (unsigned)requestType, (unsigned)status, (unsigned)records,
                    (unsigned)((txSequence - 1) & SEQUENCE_MASK));

        if (withResult && !resultFirst &&
            !sendResult(s, middle, packet, side, sideName, flowSequence, &txSequence))
            break;
        if (withResult) ++flowSequence;
    }

    std::printf("Node simulator stopped: %lu requests received.\n", received);
    closeSocket(s);
    cleanupSockets();
    return 0;
}
