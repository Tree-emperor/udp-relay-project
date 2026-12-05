#ifndef UDP_COMMON_H
#define UDP_COMMON_H

#ifdef _WIN32
#ifndef WINVER
#define WINVER 0x0601
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#ifdef _MSC_VER
#pragma comment(lib, "Ws2_32.lib")
#endif
using SocketHandle = SOCKET;
using SocketLength = int;
static const SocketHandle INVALID_UDP_SOCKET = INVALID_SOCKET;
#else
#include <sys/socket.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
using SocketHandle = int;
using SocketLength = socklen_t;
static const SocketHandle INVALID_UDP_SOCKET = -1;
#endif

#include <cstdio>
#include <chrono>
#include <thread>
#include <ctime>
#include <cctype>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

inline bool initSockets() {
#ifdef _WIN32
    WSADATA wsa;
    int error = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (error != 0) {
        std::fprintf(stderr, "WSAStartup failed: %d\n", error);
        return false;
    }
#endif
    return true;
}

inline void cleanupSockets() {
#ifdef _WIN32
    WSACleanup();
#endif
}

inline void closeSocket(SocketHandle s) {
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

inline int socketError(const char* operation) {
#ifdef _WIN32
    std::fprintf(stderr, "%s failed: WSA error %d\n", operation, WSAGetLastError());
#else
    int error = errno;
    std::fprintf(stderr, "%s failed: %s (%d)\n", operation, std::strerror(error), error);
#endif
    return 1;
}

inline bool parseIPv4(const char* ip, in_addr* address) {
#ifdef _WIN32
    return InetPtonA(AF_INET, ip, address) == 1;
#else
    return inet_pton(AF_INET, ip, address) == 1;
#endif
}

inline const char* formatIPv4(in_addr address, char* buffer) {
#ifdef _WIN32
    const char* result = InetNtopA(AF_INET, &address, buffer, INET_ADDRSTRLEN);
#else
    const char* result = inet_ntop(AF_INET, &address, buffer, INET_ADDRSTRLEN);
#endif
    return result ? result : "?";
}

// ---------------------------------------------------------------------------
// 中间层软件协议（V2.1 · 58 B 定长业务 联调稿）
// 每个 UDP 数据报固定 77 B = 2 B 网口头 + 75 B 内容区。
// 网口头 H = (来源 << 14) | (类型 << 11) | 网口传输序号，按网络字节序传输（高字节在前）。
//   bit15~14 来源：00 假负载 / 01 实物侧 / 10 虚拟侧 / 11 预留
//   bit13~11 类型：与来源联合解释，见 midproto::validCombo
//   bit10~0  序号：0~2047，每条有向 UDP 通道循环计数
// ---------------------------------------------------------------------------
namespace midproto {

static const std::size_t HEADER_SIZE = 2;
static const std::size_t CONTENT_SIZE = 75;
static const std::size_t PACKET_SIZE = 77;
static const std::size_t CRC_OFFSET = 73;             // 内容区 B73
static const std::size_t CRC_SIZE = 2;
static const std::size_t PAYLOAD_SIZE = 58;           // 0x3A，本版净业务长度
static const std::size_t PROJECT_HEADER_SIZE = 15;    // 0x82 空口帧的协议字段 B0~B14
static const unsigned char PAYLOAD_LENGTH = 0x3a;
static const unsigned short SEQUENCE_MASK = 0x07ff;  // 11 bit

// 文中示例端口，运行时可用命令行参数覆盖。
static const unsigned short DUMMY_LISTEN_PORT = 50000;   // 中间层假负载口
static const unsigned short REAL_LISTEN_PORT = 50001;    // 中间层实物口
static const unsigned short VIRTUAL_LISTEN_PORT = 50002; // 中间层虚拟口
static const unsigned short DUMMY_PEER_PORT = 51000;     // 假负载绑定
static const unsigned short REAL_PEER_PORT = 51001;      // 实物工作簇头绑定
static const unsigned short VIRTUAL_PEER_PORT = 51002;   // OMNeT++ 统一接入绑定

enum Source {
    SOURCE_DUMMY = 0,
    SOURCE_REAL = 1,
    SOURCE_VIRTUAL = 2
};

enum Type {
    TYPE_BUSINESS = 0,   // 节点侧：普通业务报文；假负载侧预留
    TYPE_NETWORK = 1,    // 节点侧：建网控制；假负载侧：分簇配置
    TYPE_OAM = 2,        // 节点侧：运行维护；假负载侧：SNR 与时延配置
    TYPE_INJECT = 3,     // 假负载侧：净业务注入指令；节点侧预留
    TYPE_ACK = 4,        // 节点侧：执行回执；假负载侧预留
    TYPE_RESULT = 5      // 节点侧：业务接收结果；假负载侧预留
};

struct Header {
    unsigned char source;
    unsigned char type;
    unsigned short sequence;
};

inline unsigned short encodeHeader(unsigned char source, unsigned char type,
                                   unsigned short sequence) {
    return static_cast<unsigned short>(
        ((static_cast<unsigned short>(source & 0x03) << 14)) |
        ((static_cast<unsigned short>(type & 0x07) << 11)) |
        (sequence & SEQUENCE_MASK));
}

inline void writeHeader(unsigned char* packet, unsigned char source,
                        unsigned char type, unsigned short sequence) {
    const unsigned short h = encodeHeader(source, type, sequence);
    packet[0] = static_cast<unsigned char>((h >> 8) & 0xff);
    packet[1] = static_cast<unsigned char>(h & 0xff);
}

inline Header readHeader(const unsigned char* packet) {
    const unsigned short h = static_cast<unsigned short>(
        (static_cast<unsigned short>(packet[0]) << 8) | packet[1]);
    Header result;
    result.source = static_cast<unsigned char>((h >> 14) & 0x03);
    result.type = static_cast<unsigned char>((h >> 11) & 0x07);
    result.sequence = static_cast<unsigned short>(h & SEQUENCE_MASK);
    return result;
}

inline unsigned char* content(unsigned char* packet) { return packet + HEADER_SIZE; }
inline const unsigned char* content(const unsigned char* packet) {
    return packet + HEADER_SIZE;
}

// 来源与类型联合编码是否出现在协议中（11 预留位一律拒绝）。
inline bool validCombo(unsigned char source, unsigned char type) {
    if (source == SOURCE_DUMMY)
        return type == TYPE_NETWORK || type == TYPE_OAM || type == TYPE_INJECT;
    if (source == SOURCE_REAL || source == SOURCE_VIRTUAL)
        return type == TYPE_BUSINESS || type == TYPE_NETWORK || type == TYPE_OAM ||
               type == TYPE_ACK || type == TYPE_RESULT;
    return false;
}

inline const char* sourceName(unsigned char source) {
    switch (source) {
        case SOURCE_DUMMY: return "dummy";
        case SOURCE_REAL: return "real";
        case SOURCE_VIRTUAL: return "virtual";
        default: return "reserved";
    }
}

inline const char* typeName(unsigned char source, unsigned char type) {
    if (source == SOURCE_DUMMY) {
        switch (type) {
            case TYPE_NETWORK: return "cluster-config";
            case TYPE_OAM: return "snr-delay-config";
            case TYPE_INJECT: return "payload-inject";
            default: break;
        }
    } else {
        switch (type) {
            case TYPE_BUSINESS: return "business";
            case TYPE_NETWORK: return "net-control";
            case TYPE_OAM: return "om";
            case TYPE_ACK: return "ack";
            case TYPE_RESULT: return "result";
            default: break;
        }
    }
    return "reserved";
}

// 1.2：同一次联调各方使用同一协议版本，并在启动日志中记录。
static const char* PROTOCOL_VERSION = "V2.1-58B-2026-12-04";

inline const char* requestTypeName(unsigned char requestType) {
    switch (requestType) {
        case 1: return "cluster-config";
        case 2: return "snr-delay-config";
        case 3: return "payload-inject";
        default: return "reserved";
    }
}

// 1.2：部署表记录节点属于实物侧还是虚拟侧。文档未定义该表格式，
// 这里给出默认映射（示例场景 1~6 实物、7~24 虚拟）并允许从 INI 覆盖。
static const unsigned char SIDE_REAL = 1;
static const unsigned char SIDE_VIRTUAL = 2;

inline const char* sideName(unsigned char side) {
    if (side == SIDE_REAL) return "real";
    if (side == SIDE_VIRTUAL) return "virtual";
    return "unknown";
}

inline unsigned char parseSideByte(const std::string& text) {
    if (text == "01" || text == "1" || text == "real") return SIDE_REAL;
    if (text == "02" || text == "2" || text == "virtual") return SIDE_VIRTUAL;
    return 0;
}

class DeploymentTable {
public:
    DeploymentTable() { reset(); }

    void reset() {
        real_.clear();
        virtual_.clear();
        for (unsigned int id = 1; id <= 24; ++id) {
            if (id <= 6) real_.insert(static_cast<unsigned char>(id));
            else virtual_.insert(static_cast<unsigned char>(id));
        }
    }

    unsigned char sideOf(unsigned char id) const {
        if (virtual_.find(id) != virtual_.end()) return SIDE_VIRTUAL;
        if (real_.find(id) != real_.end()) return SIDE_REAL;
        return 0;
    }

    bool belongs(unsigned char id, unsigned char side) const {
        return sideOf(id) == side;
    }

    std::string description() const {
        std::ostringstream out;
        appendRange(out, "real", real_);
        out << ";";
        appendRange(out, "virtual", virtual_);
        return out.str();
    }

    // 格式：real=1-6,9;virtual=7-24。任一项非法则整表不变。
    bool load(const std::string& text) {
        std::set<unsigned char> real;
        std::set<unsigned char> virtualSide;
        std::size_t position = 0;
        while (position < text.size()) {
            const std::size_t semi = text.find(';', position);
            const std::string item = text.substr(
                position, semi == std::string::npos ? std::string::npos : semi - position);
            const std::size_t equals = item.find('=');
            if (equals == std::string::npos) return false;
            const std::string key = trim(item.substr(0, equals));
            const unsigned char side = parseSideByte(key);
            if (side == 0) return false;
            std::set<unsigned char>* target =
                side == SIDE_REAL ? &real : &virtualSide;
            if (!parseIdList(trim(item.substr(equals + 1)), target)) return false;
            if (semi == std::string::npos) break;
            position = semi + 1;
        }
        if (real.empty() && virtualSide.empty()) return false;
        for (std::set<unsigned char>::const_iterator it = real.begin();
             it != real.end(); ++it)
            if (virtualSide.find(*it) != virtualSide.end()) return false;
        real_ = real;
        virtual_ = virtualSide;
        return true;
    }

private:
    static std::string trim(const std::string& text) {
        std::size_t first = text.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return "";
        std::size_t last = text.find_last_not_of(" \t\r\n");
        return text.substr(first, last - first + 1);
    }

    static bool parseIdList(const std::string& text, std::set<unsigned char>* ids) {
        std::size_t position = 0;
        while (position < text.size()) {
            const std::size_t comma = text.find(',', position);
            std::string token = trim(text.substr(
                position, comma == std::string::npos ? std::string::npos : comma - position));
            unsigned int first = 0;
            unsigned int last = 0;
            const std::size_t dash = token.find('-');
            if (!parseId(token.substr(0, dash == std::string::npos ? token.size() : dash), &first))
                return false;
            last = first;
            if (dash != std::string::npos &&
                !parseId(trim(token.substr(dash + 1)), &last))
                return false;
            if (last < first || last > 255) return false;
            for (unsigned int id = first; id <= last; ++id)
                ids->insert(static_cast<unsigned char>(id));
            if (comma == std::string::npos) break;
            position = comma + 1;
        }
        return !ids->empty();
    }

    static bool parseId(const std::string& text, unsigned int* value) {
        if (text.empty()) return false;
        unsigned int result = 0;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(text[i]))) return false;
            result = result * 10 + static_cast<unsigned int>(text[i] - '0');
            if (result > 255) return false;
        }
        *value = result;
        return true;
    }

    static void appendRange(std::ostringstream& out, const char* label,
                            const std::set<unsigned char>& ids) {
        out << label << "=";
        if (ids.empty()) return;
        unsigned int first = *ids.begin();
        unsigned int previous = first;
        bool comma = false;
        for (std::set<unsigned char>::const_iterator it = ids.begin();
             it != ids.end(); ++it) {
            const unsigned int id = *it;
            if (it != ids.begin()) {
                if (id == previous + 1) {
                    previous = id;
                    continue;
                }
                out << (comma ? "," : "");
                if (previous > first) out << first << "-" << previous;
                else out << first;
                comma = true;
                first = id;
                previous = id;
            }
        }
        out << (comma ? "," : "");
        if (previous > first) out << first << "-" << previous;
        else out << first;
    }

    std::set<unsigned char> real_;
    std::set<unsigned char> virtual_;
};

// 3.4 分簇表：B4 起每条 2 B，节点 ID + (簇 ID << 4 | 角色)。
static const unsigned char ROLE_MEMBER = 0;
static const unsigned char ROLE_WORKING_HEAD = 1;
static const unsigned char ROLE_BACKUP_HEAD = 2;

struct ClusterMember {
    unsigned char id;
    unsigned char cluster;
    unsigned char role;
    ClusterMember() : id(0), cluster(0), role(0) {}
};

class ClusterTable {
public:
    bool parse(const unsigned char* content, std::size_t count,
               std::size_t maximumCount) {
        members_.clear();
        if (count > maximumCount) return false;
        std::set<unsigned char> ids;
        for (std::size_t i = 0; i < count; ++i) {
            const unsigned char* record = content + 4 + 2 * i;
            ClusterMember member;
            member.id = record[0];
            member.cluster = static_cast<unsigned char>(record[1] >> 4);
            member.role = static_cast<unsigned char>(record[1] & 0x0f);
            if (member.id == 0 || member.cluster > 3 || member.role > ROLE_BACKUP_HEAD)
                return false;
            if (ids.find(member.id) != ids.end()) return false;
            ids.insert(member.id);
            members_.push_back(member);
        }
        return true;
    }

    std::size_t size() const { return members_.size(); }

    std::string description() const {
        std::ostringstream out;
        for (std::size_t i = 0; i < members_.size(); ++i) {
            if (i) out << ",";
            out << (unsigned)members_[i].id << ":C" << (unsigned)members_[i].cluster
                << "R" << (unsigned)members_[i].role;
        }
        return out.str();
    }

private:
    std::vector<ClusterMember> members_;
};

// 1.1：端口等参数允许写在配置文件中。仅支持 key=value，#/;/[] 开头为注释。
inline bool loadIni(const char* path, std::map<std::string, std::string>* values) {
    std::ifstream input(path);
    if (!input.good()) return false;
    std::string line;
    while (std::getline(input, line)) {
        std::size_t first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) continue;
        if (line[first] == '#' || line[first] == ';' || line[first] == '[') continue;
        const std::size_t equals = line.find('=', first);
        if (equals == std::string::npos) continue;
        std::string key = line.substr(first, equals - first);
        std::string value = line.substr(equals + 1);
        const std::string::size_type keyEnd = key.find_last_not_of(" \t\r\n");
        if (keyEnd != std::string::npos) key = key.substr(0, keyEnd + 1);
        const std::string::size_type valueFirst = value.find_first_not_of(" \t\r\n");
        if (valueFirst == std::string::npos) value.clear();
        else {
            const std::string::size_type valueEnd = value.find_last_not_of(" \t\r\n");
            value = value.substr(valueFirst, valueEnd - valueFirst + 1);
        }
        if (!key.empty()) (*values)[key] = value;
    }
    return true;
}

inline unsigned short readBigEndian16(const unsigned char* p) {
    return static_cast<unsigned short>((static_cast<unsigned short>(p[0]) << 8) | p[1]);
}

inline void writeBigEndian16(unsigned char* p, unsigned short value) {
    p[0] = static_cast<unsigned char>((value >> 8) & 0xff);
    p[1] = static_cast<unsigned char>(value & 0xff);
}

// 2.3 全部接口报文的 CRC-16/CCITT-FALSE（IBM-3740）。
// 多项式 0x1021，初值 0xFFFF，输入/输出不反射，最终异或 0x0000。
// 覆盖内容区 B0~B72 共 73 B；B73 写高字节，B74 写低字节。
// 自检："123456789" -> 0x29B1。
inline unsigned short crc16ccitt(const unsigned char* content) {
    unsigned short crc = 0xffff;
    for (std::size_t i = 0; i < CRC_OFFSET; ++i) {
        crc = static_cast<unsigned short>(
            crc ^ static_cast<unsigned short>(static_cast<unsigned short>(content[i]) << 8));
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000)
                ? static_cast<unsigned short>((crc << 1) ^ 0x1021)
                : static_cast<unsigned short>(crc << 1);
        }
    }
    return crc;
}

inline void writeCrc(unsigned char* content) {
    const unsigned short crc = crc16ccitt(content);
    writeBigEndian16(content + CRC_OFFSET, crc);
}

inline bool checkCrc(const unsigned char* content) {
    return readBigEndian16(content + CRC_OFFSET) == crc16ccitt(content);
}

// 4.3 序号、乱序与会话启动。每条有向通道各自维护一套。
// 期望序号为 E、收到 S 时 d=(S-E) mod 2048：
//   d=0 交付并释放连续缓存；1~1023 在窗口内缓存；1024 重同步；
//   1025~2047 旧包或重复包剔除。等待超时则跳到最近的已缓存包。
struct WindowResult {
    std::vector<std::vector<unsigned char> > deliver;
    bool duplicate;
    bool resync;
    bool gapReported;
    unsigned short gapFrom;
    unsigned short gapTo;

    WindowResult()
        : duplicate(false), resync(false), gapReported(false), gapFrom(0), gapTo(0) {}
};

class SequenceWindow {
public:
    explicit SequenceWindow(std::size_t capacity = 64)
        : expected_(0), capacity_(capacity), initialized_(false),
          lastDeliver_(std::chrono::steady_clock::now()) {
        if (capacity_ > 1023) capacity_ = 1023;
    }

    WindowResult accept(unsigned short sequence,
                        const unsigned char* data, std::size_t length) {
        WindowResult result;
        if (!initialized_) {
            // 会话首包即对齐并交付；期望序号必须推进到下一包，
            // 否则第二包会被当成超前包缓存，直到超时才转发。
            initialized_ = true;
            expected_ = static_cast<unsigned short>((sequence + 1) & SEQUENCE_MASK);
            result.deliver.push_back(std::vector<unsigned char>(data, data + length));
            advance(result);
            lastDeliver_ = std::chrono::steady_clock::now();
            return result;
        }

        const unsigned short distance = static_cast<unsigned short>(
            (static_cast<unsigned int>(sequence) -
             static_cast<unsigned int>(expected_)) & SEQUENCE_MASK);

        if (distance == 0) {
            // 直接交付同样要推进期望序号，否则下一包会被误判为超前包。
            expected_ = static_cast<unsigned short>((sequence + 1) & SEQUENCE_MASK);
            result.deliver.push_back(std::vector<unsigned char>(data, data + length));
            advance(result);
            lastDeliver_ = std::chrono::steady_clock::now();
        } else if (distance <= capacity_) {
            if (pending_.find(sequence) == pending_.end())
                pending_[sequence] = std::vector<unsigned char>(data, data + length);
        } else if (distance == 1024) {
            result.resync = true;
            reportGap(result, expected_, sequence);
            pending_.clear();
            expected_ = static_cast<unsigned short>((sequence + 1) & SEQUENCE_MASK);
            result.deliver.push_back(std::vector<unsigned char>(data, data + length));
            advance(result);
            lastDeliver_ = std::chrono::steady_clock::now();
        } else {
            result.duplicate = true;
            result.gapTo = sequence;
        }
        return result;
    }

    // 缺号等待超时后跳到最近已缓存的后续包，记录缺失区间。
    WindowResult flushTimeout(std::size_t timeoutMs) {
        WindowResult result;
        if (pending_.empty()) return result;
        const std::size_t waited = static_cast<std::size_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - lastDeliver_).count());
        if (waited < timeoutMs) return result;

        const unsigned short next = pending_.begin()->first;
        reportGap(result, expected_, next);
        expected_ = next;
        advance(result);
        lastDeliver_ = std::chrono::steady_clock::now();
        return result;
    }

    unsigned short expected() const { return expected_; }

private:
    void reportGap(WindowResult& result, unsigned short from, unsigned short to) {
        result.gapReported = (from != to);
        result.gapFrom = from;
        result.gapTo = to;
    }

    void advance(WindowResult& result) {
        for (;;) {
            std::map<unsigned short, std::vector<unsigned char> >::iterator it =
                pending_.find(expected_);
            if (it == pending_.end()) break;
            result.deliver.push_back(it->second);
            pending_.erase(it);
            expected_ = static_cast<unsigned short>((expected_ + 1) & SEQUENCE_MASK);
        }
    }

    unsigned short expected_;
    std::size_t capacity_;
    bool initialized_;
    std::chrono::steady_clock::time_point lastDeliver_;
    std::map<unsigned short, std::vector<unsigned char> > pending_;
};

}  // namespace midproto

// Wall-clock text is for logs, not for precise cross-computer timing.
inline void formatTimestamp(char* buffer, std::size_t capacity) {
    const auto now = std::chrono::system_clock::now();
    const auto seconds = std::chrono::time_point_cast<std::chrono::seconds>(now);
    const int ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now - seconds).count());
    const std::time_t value = std::chrono::system_clock::to_time_t(seconds);
    std::tm local = {};
#ifdef _WIN32
    localtime_s(&local, &value);
#else
    localtime_r(&value, &local);
#endif
    std::snprintf(buffer, capacity, "%02d:%02d:%02d.%03d",
                  local.tm_hour, local.tm_min, local.tm_sec, ms);
}

#endif
