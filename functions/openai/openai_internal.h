#pragma once

#include "utils.h"

#include <jsoncpp/json/json.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <netdb.h>
#include <regex>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace openai_internal {

/// 把可能混进来的 SSE（"data: {...}\ndata: [DONE]"）解析成 JSON。
///
/// 为什么需要：中转（new-api）在上游超时时会把上游的**流式原文**直接透传，
/// 即使请求是 stream=false。
inline Json::Value parse_api_response(const std::string &raw)
{
    if (raw.empty()) return Json::Value();

    {
        Json::Value root;
        Json::Reader re;
        if (re.parse(raw, root)) return root;
    }

    Json::Value last_with_choices;
    size_t pos = 0;
    bool saw_any = false;
    while (pos < raw.size()) {
        size_t eol = raw.find('\n', pos);
        if (eol == std::string::npos) eol = raw.size();
        std::string line = raw.substr(pos, eol - pos);
        pos = eol + 1;

        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();

        const std::string prefix = "data:";
        if (line.size() < prefix.size() ||
            line.compare(0, prefix.size(), prefix) != 0) {
            continue;
        }
        std::string payload = line.substr(prefix.size());
        while (!payload.empty() && payload.front() == ' ') payload.erase(0, 1);
        if (payload.empty() || payload == "[DONE]") continue;

        Json::Value chunk;
        Json::Reader re;
        if (!re.parse(payload, chunk)) continue;
        saw_any = true;
        if (chunk.isMember("choices") && chunk["choices"].isArray() &&
            !chunk["choices"].empty()) {
            last_with_choices = chunk;
        }
        else if (last_with_choices.isNull() && chunk.isMember("choices")) {
            last_with_choices = chunk;
        }
    }

    if (!last_with_choices.isNull()) return last_with_choices;
    if (saw_any) {
        Json::Value v;
        v["__sse_empty__"] = true;
        return v;
    }
    return Json::Value();
}

/// 标准 base64 编码。
inline std::string b64_encode(const std::string &in)
{
    static const char *tbl =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    while (i + 2 < in.size()) {
        unsigned v = (static_cast<unsigned char>(in[i]) << 16) |
                     (static_cast<unsigned char>(in[i + 1]) << 8) |
                     static_cast<unsigned char>(in[i + 2]);
        out += tbl[(v >> 18) & 0x3f];
        out += tbl[(v >> 12) & 0x3f];
        out += tbl[(v >> 6) & 0x3f];
        out += tbl[v & 0x3f];
        i += 3;
    }
    if (i + 1 == in.size()) {
        unsigned v = static_cast<unsigned char>(in[i]) << 16;
        out += tbl[(v >> 18) & 0x3f];
        out += tbl[(v >> 12) & 0x3f];
        out += "==";
    }
    else if (i + 2 == in.size()) {
        unsigned v = (static_cast<unsigned char>(in[i]) << 16) |
                     (static_cast<unsigned char>(in[i + 1]) << 8);
        out += tbl[(v >> 18) & 0x3f];
        out += tbl[(v >> 12) & 0x3f];
        out += tbl[(v >> 6) & 0x3f];
        out += '=';
    }
    return out;
}

/// 二进制安全的读文件。不能用框架的 readfile —— 它用 getline 逐行拼 "\n"。
inline std::string read_binary(const std::filesystem::path &path)
{
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f.is_open()) return "";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

/// 二进制安全的写文件。
inline bool write_binary(const std::filesystem::path &path, const std::string &data)
{
    std::ofstream f(path, std::ios::out | std::ios::binary);
    if (!f.is_open()) return false;
    f.write(data.data(), static_cast<std::streamsize>(data.size()));
    return f.good();
}

/// 原子写文件：先写同目录临时文件并校验写入成功，再 rename 覆盖目标。
inline bool write_text_atomic(const std::filesystem::path &path,
                              const std::string &data)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    if (path.has_parent_path()) {
        fs::create_directories(path.parent_path(), ec);
        if (ec) return false;
    }

    static std::atomic<uint64_t> seq{0};
    const fs::path tmp_path =
        path.string() + ".tmp." + std::to_string(static_cast<long>(getpid())) +
        "." + std::to_string(++seq);

    {
        std::ofstream f(tmp_path,
                        std::ios::out | std::ios::binary | std::ios::trunc);
        if (!f.is_open()) return false;
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        f.flush();
        if (!f.good()) {
            f.close();
            fs::remove(tmp_path, ec);
            return false;
        }
    }

    fs::rename(tmp_path, path, ec);
    if (ec) {
        fs::remove(tmp_path, ec);
        return false;
    }
    return true;
}

/// SHA-256（十六进制）。只用于图片内容寻址去重，不是安全用途。
inline std::string sha256_hex(const std::string &data)
{
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
        0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
        0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
        0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
        0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };

    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

    const uint64_t bit_len = static_cast<uint64_t>(data.size()) * 8;
    std::vector<unsigned char> msg(data.begin(), data.end());
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0x00);
    for (int i = 7; i >= 0; --i) {
        msg.push_back(static_cast<unsigned char>((bit_len >> (i * 8)) & 0xff));
    }

    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(msg[off + i * 4]) << 24) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 2]) << 8) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 3]));
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 =
                rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 =
                rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    static const char *hex = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (int i = 0; i < 8; ++i) {
        for (int j = 7; j >= 0; --j) {
            out.push_back(hex[(h[i] >> (j * 4)) & 0xf]);
        }
    }
    return out;
}

/// 任意 JSON 值安全转字符串。
///
/// 为什么需要：中转（new-api）返回的 error.message 可能是对象
/// （如 422 的 {"detail":[...]}），reasoning_content 可能是数组；
/// jsoncpp 对非字符串直接 asString() 会抛 LogicError
/// "Type is not convertible to string"，整个 process() 被异常打断。
inline std::string json_to_string(const Json::Value &v)
{
    if (v.isString()) return v.asString();
    if (v.isNull()) return std::string();
    if (v.isBool()) return v.asBool() ? "true" : "false";
    if (v.isInt64() || v.isUInt64() || v.isInt() || v.isUInt()) {
        char buf[32];
        if (v.isUInt64()) snprintf(buf, sizeof(buf), "%llu",
                                   static_cast<unsigned long long>(v.asUInt64()));
        else snprintf(buf, sizeof(buf), "%lld",
                      static_cast<long long>(v.asInt64()));
        return buf;
    }
    if (v.isDouble()) {
        char buf[40];
        snprintf(buf, sizeof(buf), "%g", v.asDouble());
        return buf;
    }
    Json::StreamWriterBuilder wb;
    wb["indentation"] = "";
    wb["emitUTF8"] = true;
    return Json::writeString(wb, v);
}

/// 任意 JSON 值安全转整数，失败返回 def。
inline int64_t json_to_int64(const Json::Value &v, int64_t def = 0)
{
    if (v.isInt64() || v.isUInt64() || v.isInt() || v.isUInt()) {
        return v.asInt64();
    }
    if (v.isDouble()) return static_cast<int64_t>(v.asDouble());
    if (v.isString()) {
        try {
            return std::stoll(trim(v.asString()));
        }
        catch (...) {
            return def;
        }
    }
    return def;
}

/// 从 chat.completion 的 message.content 里取纯文本。
///
/// 为什么需要：部分上游（Mistral 开启 reasoning_effort 后、Anthropic 系
/// 中转）返回的 content 不再是字符串，而是 content blocks 数组：
///   [{"type":"thinking",...},{"type":"text","text":"答案"}]
/// jsoncpp 对数组调用 asString() 会返回空串，于是正文被判为空，bot 就会
/// 误报"空返回/只输出了思考"。这里统一提取所有 text 块并拼接。
inline std::string message_content_text(const Json::Value &content)
{
    if (content.isString()) return content.asString();
    if (!content.isArray()) return std::string();

    std::string out;
    for (const auto &part : content) {
        if (part.isString()) {
            out += part.asString();
            continue;
        }
        if (!part.isObject()) continue;
        const std::string type =
            (!part.isMember("type") || part["type"].isNull())
                ? std::string("text")
                : json_to_string(part["type"]);
        if (type == "text") {
            std::string t =
                part.isMember("text") ? json_to_string(part["text"]) : std::string();
            if (t.empty() && part.isMember("content")) {
                t = message_content_text(part["content"]);
            }
            out += t;
        }
    }
    return out;
}

/// 从 content blocks 里取思考文本（thinking / reasoning / redacted_thinking）。
/// Mistral 开启 reasoning 后会把内容放进 {"type":"thinking","thinking":[{"text":...}]}。
inline std::string message_thinking_text(const Json::Value &content)
{
    if (!content.isArray()) return std::string();

    std::string out;
    for (const auto &part : content) {
        if (!part.isObject()) continue;
        const std::string type = json_to_string(part["type"]);
        if (type != "thinking" && type != "reasoning" &&
            type != "redacted_thinking") {
            continue;
        }
        const Json::Value &th = part["thinking"];
        if (th.isArray()) {
            for (const auto &seg : th) {
                if (seg.isObject()) out += json_to_string(seg["text"]);
                else out += json_to_string(seg);
            }
        }
        else if (!th.isNull()) {
            out += json_to_string(th);
        }
        out += "\n";
    }
    return out;
}

inline int64_t estimate_text_tokens(const std::string &s)
{
    int64_t ascii = 0, cjk = 0;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            ascii++;
            i++;
        }
        else {
            int len = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : (c >= 0xC0) ? 2 : 1;
            cjk++;
            i += len;
        }
    }
    return ascii * 28 / 100 + cjk * 3 / 2;
}

inline int64_t content_tokens(const Json::Value &content)
{
    static const int64_t kImageTokens = 1100;
    if (content.isString()) return estimate_text_tokens(content.asString());
    if (!content.isArray()) return 0;

    int64_t total = 0;
    for (const auto &part : content) {
        if (!part.isObject()) continue;
        std::string type =
            part.isMember("type") ? json_to_string(part["type"]) : std::string();
        if (type == "text") {
            total += estimate_text_tokens(
                part.isMember("text") ? json_to_string(part["text"]) : std::string());
        }
        else if (type == "image_ref" || type == "image_url") {
            total += kImageTokens;
        }
    }
    return total;
}

inline int64_t getlength(const Json::Value &J)
{
    int64_t l = 0;
    for (const auto &msg : J) {
        l += content_tokens(msg["content"]);
    }
    return l;
}

inline bool isASCII(const std::string &s)
{
    return !std::any_of(s.begin(), s.end(), [](char c) {
        return static_cast<unsigned char>(c) > 127;
    });
}

inline bool json_array_starts_with(const Json::Value &value,
                                   const Json::Value &prefix)
{
    if (!value.isArray() || !prefix.isArray()) return false;
    if (value.size() < prefix.size()) return false;
    for (Json::ArrayIndex i = 0; i < prefix.size(); ++i) {
        if (value[i] != prefix[i]) return false;
    }
    return true;
}

inline bool extract_leading_reply_id(const std::string &message,
                                     int64_t &reply_id)
{
    if (!starts_with(message, "[CQ:reply,id=")) return false;

    size_t id_start = 13;
    size_t id_end = message.find_first_of(",]", id_start);
    if (id_end == std::string::npos || id_end <= id_start) return false;

    try {
        reply_id = std::stoll(message.substr(id_start, id_end - id_start));
        return true;
    }
    catch (...) {
        reply_id = -1;
        return false;
    }
}

inline void strip_leading_reply_segment(std::string &message, int64_t &reply_id)
{
    if (!extract_leading_reply_id(message, reply_id)) return;

    size_t pos = message.find(']');
    if (pos != std::string::npos) {
        message = trim(message.substr(pos + 1));
    }
}

inline void send_forward_text(const std::string &content, const msg_meta &conf,
                              const std::string &node_name)
{
    if (conf.p == nullptr) return;

    Json::Value J;
    Json::Value node;
    node["type"] = "node";
    node["data"]["name"] = node_name;
    node["data"]["uin"] = std::to_string(conf.p->get_botqq());
    node["data"]["content"] = string_to_messageArr(content);
    J["messages"].append(node);

    if (conf.message_type == "group") {
        J["group_id"] = conf.group_id;
        conf.p->cq_send("send_group_forward_msg", J);
    }
    else {
        J["user_id"] = conf.user_id;
        conf.p->cq_send("send_private_forward_msg", J);
    }
}

inline bool is_blocked_ipv4(uint32_t ip)
{
    const uint8_t a = static_cast<uint8_t>((ip >> 24) & 0xFFu);
    const uint8_t b = static_cast<uint8_t>((ip >> 16) & 0xFFu);
    const uint8_t c = static_cast<uint8_t>((ip >> 8) & 0xFFu);
    if (a == 0) return true;                                  // 0.0.0.0/8
    if (a == 10) return true;                                 // 10.0.0.0/8
    if (a == 100 && (b & 0xC0u) == 64) return true;           // 100.64.0.0/10 (CGNAT/Tailscale)
    if (a == 127) return true;                                // 127.0.0.0/8
    if (a == 169 && b == 254) return true;                    // 169.254.0.0/16
    if (a == 172 && (b & 0xF0u) == 16) return true;           // 172.16.0.0/12 (RFC1918/Docker)
    if (a == 192 && b == 0 && c == 0) return true;            // 192.0.0.0/24
    if (a == 192 && b == 0 && c == 2) return true;            // 192.0.2.0/24
    if (a == 192 && b == 168) return true;                    // 192.168.0.0/16
    if (a == 198 && (b == 18 || b == 19)) return true;        // 198.18.0.0/15
    if (a == 198 && b == 51 && c == 100) return true;         // 198.51.100.0/24
    if (a == 203 && b == 0 && c == 113) return true;          // 203.0.113.0/24
    if (a >= 224) return true;                                // multicast & reserved
    return false;
}

inline bool is_blocked_ipv6(const struct in6_addr &addr)
{
    const uint8_t *b = addr.s6_addr;
    bool all_zero = true;
    for (int i = 0; i < 16; ++i) {
        if (b[i] != 0) {
            all_zero = false;
            break;
        }
    }
    if (all_zero) return true;

    bool is_loopback = true;
    for (int i = 0; i < 15; ++i) {
        if (b[i] != 0) {
            is_loopback = false;
            break;
        }
    }
    if (is_loopback && b[15] == 1) return true;

    bool is_v4_mapped = true;
    for (int i = 0; i < 10; ++i) {
        if (b[i] != 0) {
            is_v4_mapped = false;
            break;
        }
    }
    if (is_v4_mapped && b[10] == 0xFF && b[11] == 0xFF) {
        uint32_t v4 = (static_cast<uint32_t>(b[12]) << 24) |
                      (static_cast<uint32_t>(b[13]) << 16) |
                      (static_cast<uint32_t>(b[14]) << 8) |
                      static_cast<uint32_t>(b[15]);
        return is_blocked_ipv4(v4);
    }

    if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xFF && b[3] == 0x9B &&
        b[4] == 0 && b[5] == 0 && b[6] == 0 && b[7] == 0 &&
        b[8] == 0 && b[9] == 0 && b[10] == 0 && b[11] == 0) {
        uint32_t v4 = (static_cast<uint32_t>(b[12]) << 24) |
                      (static_cast<uint32_t>(b[13]) << 16) |
                      (static_cast<uint32_t>(b[14]) << 8) |
                      static_cast<uint32_t>(b[15]);
        return is_blocked_ipv4(v4);
    }

    bool first_12_zero = true;
    for (int i = 0; i < 12; ++i) {
        if (b[i] != 0) {
            first_12_zero = false;
            break;
        }
    }
    if (first_12_zero) return true;

    if ((b[0] & 0xFEu) == 0xFCu) return true;                  // fc00::/7
    if (b[0] == 0xFEu && (b[1] & 0xC0u) == 0x80u) return true; // fe80::/10
    if (b[0] == 0xFEu && (b[1] & 0xC0u) == 0xC0u) return true; // fec0::/10
    if (b[0] == 0xFFu) return true;                            // ff00::/8
    if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0D && b[3] == 0xB8) {
        return true; // 2001:db8::/32
    }
    return false;
}

/// 校验 web_fetch 目标 URL：只允许公网可路由的 http(s) 地址，拒绝回环/内网/保留段。
inline bool validate_public_http_url(const std::string &url,
                                     std::string &out_err)
{
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7F) {
            out_err = "URL 含非法空白或控制字符。";
            return false;
        }
    }

    size_t scheme_end = url.find("://");
    if (scheme_end == std::string::npos) {
        out_err = "仅支持 http:// 或 https:// 协议的 URL。";
        return false;
    }
    std::string scheme = url.substr(0, scheme_end);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (scheme != "http" && scheme != "https") {
        out_err = "仅支持 http:// 或 https:// 协议的 URL。";
        return false;
    }

    const size_t auth_start = scheme_end + 3;
    size_t auth_end = url.find_first_of("/?#", auth_start);
    if (auth_end == std::string::npos) auth_end = url.size();
    const std::string authority = url.substr(auth_start, auth_end - auth_start);
    if (authority.empty()) {
        out_err = "URL 缺少主机名。";
        return false;
    }
    if (authority.find('@') != std::string::npos) {
        out_err = "URL 不允许包含认证信息（@）。";
        return false;
    }

    std::string host;
    std::string port_str;
    if (authority.front() == '[') {
        size_t close = authority.find(']');
        if (close == std::string::npos || close <= 1) {
            out_err = "URL 中的 IPv6 地址格式无效。";
            return false;
        }
        host = authority.substr(1, close - 1);
        if (host.find('%') != std::string::npos) {
            out_err = "URL 不允许包含 IPv6 区域标识。";
            return false;
        }
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') {
                out_err = "URL 主机格式无效。";
                return false;
            }
            port_str = authority.substr(close + 2);
        }
    }
    else {
        size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            host = authority.substr(0, colon);
            port_str = authority.substr(colon + 1);
        }
        else {
            host = authority;
        }
    }

    if (!port_str.empty()) {
        if (!std::all_of(port_str.begin(), port_str.end(),
                         [](unsigned char c) { return std::isdigit(c); })) {
            out_err = "URL 端口号无效。";
            return false;
        }
        try {
            long p = std::stol(port_str);
            if (p < 1 || p > 65535) {
                out_err = "URL 端口号超出范围。";
                return false;
            }
        }
        catch (...) {
            out_err = "URL 端口号无效。";
            return false;
        }
    }

    std::transform(host.begin(), host.end(), host.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    while (!host.empty() && host.back() == '.') host.pop_back();
    if (host.empty()) {
        out_err = "URL 缺少主机名。";
        return false;
    }

    auto has_suffix = [](const std::string &s, const std::string &suf) {
        return s.size() >= suf.size() &&
               s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
    };
    if (host == "localhost" || has_suffix(host, ".localhost") ||
        has_suffix(host, ".local") || has_suffix(host, ".internal")) {
        out_err = "禁止抓取本地或内网地址。";
        return false;
    }

    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = nullptr;
    int gai = getaddrinfo(host.c_str(), nullptr, &hints, &res);
    if (gai != 0 || res == nullptr) {
        out_err = "无法解析目标主机名。";
        return false;
    }

    bool saw_addr = false;
    bool blocked = false;
    for (struct addrinfo *p = res; p != nullptr; p = p->ai_next) {
        if (p->ai_family == AF_INET) {
            saw_addr = true;
            const auto *sin =
                reinterpret_cast<const struct sockaddr_in *>(p->ai_addr);
            if (is_blocked_ipv4(ntohl(sin->sin_addr.s_addr))) {
                blocked = true;
                break;
            }
        }
        else if (p->ai_family == AF_INET6) {
            saw_addr = true;
            const auto *sin6 =
                reinterpret_cast<const struct sockaddr_in6 *>(p->ai_addr);
            if (is_blocked_ipv6(sin6->sin6_addr)) {
                blocked = true;
                break;
            }
        }
        else {
            blocked = true;
            break;
        }
    }
    freeaddrinfo(res);

    if (!saw_addr) {
        out_err = "目标主机未解析出有效 IP 地址。";
        return false;
    }
    if (blocked) {
        out_err = "禁止抓取回环、内网或保留网段地址。";
        return false;
    }
    return true;
}

} // namespace openai_internal
