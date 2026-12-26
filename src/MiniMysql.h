// ============================================================================
// MiniMysql.h —— 极简 MySQL 客户端（只读一个整数用）
//
// 为什么自己写（服主 2026-09-22 的架构约束）：
//   「插件除了 asaapi 的那个官方权限插件和 modui 以外，不要有其他依赖项，
//     能配置的都放到配置文件」
//   ⇒ 不能带 libmysql.dll / 不能依赖 ArkShop 插件
//   ⇒ 但【点数存在 MySQL 里】，插件要自己读
//
// 权威先例：ArkShop.dll 的依赖表里【只有 WS2_32.dll】，没有任何 mysql 客户端 dll
//   ⇒ 证明"用 Windows 套接字自己实现 MySQL 协议"这条路是通的 ✓
//
// 本文件只依赖：WS2_32（套接字）+ bcrypt（SHA1/SHA256/HMAC，都是 Windows 系统库）
//   ⇒ 不算第三方依赖 ✓
//
// 能力范围（够用就好，不做通用客户端）：
//   - 读 server greeting、握手响应
//   - 认证：mysql_native_password（完整）/ caching_sha2_password（快路径）
//   - 一条 COM_QUERY，读结果集第一行第一列
//   - 全程带超时，失败就返回 false（调用方降级）
// ============================================================================
#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>
#include <string>
#include <vector>
#include <cstdint>
#include <mutex>
#include "DbServerError.h"
#include "DbAuthTerminal.h"
#include "DbGreeting.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")

namespace minimysql
{
    // ────────────────────────────────── 小工具

    inline uint16_t Rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
    inline uint32_t Rd24(const uint8_t* p) { return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16)); }
    inline uint32_t Rd32(const uint8_t* p) { return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); }

    // Windows 系统库算哈希（避免自己写 SHA，少一堆出错点）
    inline bool Hash(BCRYPT_ALG_HANDLE alg, const std::vector<uint8_t>& in, std::vector<uint8_t>& out)
    {
        BCRYPT_HASH_HANDLE h = nullptr;
        if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) < 0) return false;
        if (BCryptHashData(h, (PUCHAR)in.data(), (ULONG)in.size(), 0) < 0) { BCryptDestroyHash(h); return false; }
        DWORD objSize = 0, cb = 0;
        BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objSize, sizeof(objSize), &cb, 0);
        // 直接按算法输出长度取
        DWORD hashLen = 0, cb2 = 0;
        BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, (PUCHAR)&hashLen, sizeof(hashLen), &cb2, 0);
        out.assign(hashLen, 0);
        bool ok = (BCryptFinishHash(h, out.data(), hashLen, 0) >= 0);
        BCryptDestroyHash(h);
        return ok;
    }

    inline bool Sha1(const std::vector<uint8_t>& in, std::vector<uint8_t>& out)
    {
        BCRYPT_ALG_HANDLE a = nullptr;
        if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA1_ALGORITHM, nullptr, 0) < 0) return false;
        bool ok = Hash(a, in, out);
        BCryptCloseAlgorithmProvider(a, 0);
        return ok;
    }

    inline bool Sha256(const std::vector<uint8_t>& in, std::vector<uint8_t>& out)
    {
        BCRYPT_ALG_HANDLE a = nullptr;
        if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
        bool ok = Hash(a, in, out);
        BCryptCloseAlgorithmProvider(a, 0);
        return ok;
    }

    // ────────────────────────────────── 连接对象

    //  traitfix8h（3）：Winsock 只初始化一次 —— 原来 Open() 每次连库都 WSAStartup、
    //   Close() 从不 WSACleanup，引用计数只增不减（泄漏）。改成进程内一次性初始化：
    //   线程安全（call_once），且【不在】Close() 里配对 WSACleanup —— 短连接反复
    //   开关 Winsock 反而更差；进程退出由系统回收。失败路径同样不会重复初始化
    //   （once_flag 消费一次即定，WSAStartup 失败 ⇒ 之后所有 Open 都如实报错）。
    inline bool EnsureWsaStartup(std::string& err)
    {
        static std::once_flag wsa_once;
        static bool wsa_ok = false;
        std::call_once(wsa_once, []()
        {
            WSADATA wsa;
            wsa_ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
        });
        if (!wsa_ok) { err = "WSAStartup failed"; return false; }
        return true;
    }

    class Conn
    {
    public:
        ~Conn() { Close(); }

        // 连上去并完成认证。失败返回 false（调用方降级到 push 模式）
        bool Open(const std::string& host, int port,
                  const std::string& user, const std::string& pass,
                  const std::string& db, std::string& err, int* serverError = nullptr)
        {
            if (serverError) *serverError = 0;
            if (!EnsureWsaStartup(err)) return false;

            addrinfo hints = {};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            hints.ai_protocol = IPPROTO_TCP;
            addrinfo* res = nullptr;
            char portStr[16];
            sprintf_s(portStr, "%d", port);
            if (getaddrinfo(host.c_str(), portStr, &hints, &res) != 0 || res == nullptr)
            {
                err = "resolve failed: " + host;
                return false;
            }
            sock_ = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
            if (sock_ == INVALID_SOCKET) { freeaddrinfo(res); err = "socket failed"; return false; }

            // 连接 + 收发超时（★ 必须设，否则服务器卡住会拖死游戏线程）
            DWORD tv = 5000;
            setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
            setsockopt(sock_, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));

            // ★ 线程修复：connect() 本身是阻塞调用，【不受】上面 SO_RCVTIMEO/SO_SNDTIMEO 管 ——
            //   Windows 上对不可达主机默认要卡 ~21 秒（TCP 重传退避），数据库一挂游戏线程就被拖死。
            //   改法：先用非阻塞 connect 发起，再 select(5 秒) 等可写/出错，到点没连上就算失败；
            //   之后恢复阻塞模式（后面的收发继续靠 SO_RCVTIMEO/SO_SNDTIMEO）。
            {
                u_long nb = 1;
                ioctlsocket(sock_, FIONBIO, &nb);
                int cr = connect(sock_, res->ai_addr, (int)res->ai_addrlen);
                bool okc = false;
                if (cr == 0)
                {
                    okc = true;                            // 立即连上（本机/低延迟局域网常见）
                }
                else if (WSAGetLastError() == WSAEWOULDBLOCK)
                {
                    fd_set we, ee;
                    FD_ZERO(&we); FD_ZERO(&ee);
                    FD_SET(sock_, &we); FD_SET(sock_, &ee);
                    timeval ctv;
                    ctv.tv_sec  = tv / 1000;               // 与收发超时同源：5 秒
                    ctv.tv_usec = (tv % 1000) * 1000;
                    const int sr = select(0, nullptr, &we, &ee, &ctv);
                    if (sr > 0 && FD_ISSET(sock_, &we) && !FD_ISSET(sock_, &ee))
                    {
                        int soerr = 0;
                        int slen = (int)sizeof(soerr);
                        if (getsockopt(sock_, SOL_SOCKET, SO_ERROR, (char*)&soerr, &slen) == 0 && soerr == 0)
                            okc = true;
                    }
                }
                u_long bmode = 0;
                ioctlsocket(sock_, FIONBIO, &bmode);       // 恢复阻塞模式
                if (!okc)
                {
                    freeaddrinfo(res);
                    err = "connect failed or timeout (5s)";
                    Close();
                    return false;
                }
            }
            freeaddrinfo(res);

            if (!Handshake(user, pass, db, err, serverError)) { Close(); return false; }
            return true;
        }

        void Close()
        {
            if (sock_ != INVALID_SOCKET) { closesocket(sock_); sock_ = INVALID_SOCKET; }
        }

        // 执行一条【不返回结果集】的语句（CREATE / INSERT / UPDATE）。
        // 只关心 OK 还是 ERR —— 用于"自建数据库"那三件事
        bool Exec(const std::string& sql, std::string& err)
        {
            unsigned long long affected = 0;
            return Exec(sql, affected, err);
        }

        //  修复（R-01②③）：
        //    ② 0xFE 是 EOF 包、不是 OK —— 只有 0x00 才是"执行成功"。
        //      原来把 0xFE 也当成功，恰恰会吃到上一条 SELECT 残留的终止 EOF。
        //    ③ OK 包里带 affected_rows（扣点/退款要凭它确认"真的改到了 1 行"），
        //      解析出来给调用方；不关心行数的旧签名走上面的转发。
        bool Exec(const std::string& sql, unsigned long long& affected, std::string& err)
        {
            if (sock_ == INVALID_SOCKET) { err = "not connected"; return false; }
            seq_ = 0;                                     // 新命令序号从 0 重开
            std::vector<uint8_t> q;
            q.push_back(0x03);                            // COM_QUERY
            q.insert(q.end(), sql.begin(), sql.end());
            if (!WritePacket(q, err)) return false;

            std::vector<uint8_t> pkt;
            if (!ReadPacket(pkt, err)) return false;
            if (pkt.empty()) { err = "empty response"; return false; }
            if (pkt[0] == 0xFF) { err = "server error: " + ErrText(pkt); return false; }
            if (pkt[0] != 0x00)
            {
                err = "unexpected response for non-select";
                return false;
            }
            // OK 包结构：0x00 + affected_rows(lenenc) + last_insert_id(lenenc) + status(2) + warnings(2)
            affected = 0;
            size_t pos = 1;
            uint64_t n = 0;
            if (!ReadLenEnc(pkt, pos, n)) { err = "bad OK packet"; return false; }
            affected = (unsigned long long)n;
            return true;
        }

        // 执行一条查询，返回第一行第一列的字符串（无行返回 false）
        bool QueryOne(const std::string& sql, std::string& out, std::string& err)
        {
            if (sock_ == INVALID_SOCKET) { err = "not connected"; return false; }
            // ★ MySQL 协议：每条【新命令】的包序号都必须从 0 重新开始
            //   （否则服务器回 "Got packets out of order" —— 2026-09-22 实测踩到）
            seq_ = 0;
            std::vector<uint8_t> q;
            q.push_back(0x03);                       // COM_QUERY
            q.insert(q.end(), sql.begin(), sql.end());
            if (!WritePacket(q, err)) return false;

            std::vector<uint8_t> pkt;
            if (!ReadPacket(pkt, err)) return false;
            if (pkt.empty()) { err = "empty response"; return false; }

            if (pkt[0] == 0xFF)                      // ERR
            {
                err = "server error: " + ErrText(pkt);
                return false;
            }
            if (pkt[0] == 0x00) { err = "OK packet (no rows)"; return false; }

            // 结果集：先读列数（length-encoded int）
            size_t pos = 0;
            uint64_t ncols = 0;
            if (!ReadLenEnc(pkt, pos, ncols)) { err = "bad column count"; return false; }

            // 跳过列定义（ncols 个包）
            for (uint64_t i = 0; i < ncols; ++i)
            {
                std::vector<uint8_t> tmp;
                if (!ReadPacket(tmp, err)) return false;
            }
            // 读过 EOF（CLIENT_DEPRECATE_EOF 未开，所以有 EOF 包）
            {
                std::vector<uint8_t> tmp;
                if (!ReadPacket(tmp, err)) return false;
            }
            // 读第一行
            std::vector<uint8_t> row;
            if (!ReadPacket(row, err)) return false;
            // EOF 包负载 < 9 字节（0xFE + status(2) + warnings(2)）；数据行首字段若恰是
            //   8 字节 lenenc 也会以 0xFE 开头 ⇒ 按长度区分，不能只看首字节
            if (!row.empty() && row[0] == 0xFE && row.size() < 9) { err = "no rows"; return false; }   // EOF = 空结果
            if (!row.empty() && row[0] == 0xFF) { err = "server error: " + ErrText(row); return false; }

            size_t rp = 0;
            uint64_t len = 0;
            if (!ReadLenEnc(row, rp, len)) { err = "bad row"; return false; }
            if (len == 0xFFFFFFFFFFFFFFFFULL) { out.clear(); return DrainResultSet(err); }           // NULL
            if (rp + len > row.size()) { err = "row overflow"; return false; }
            out.assign((const char*)row.data() + rp, (size_t)len);
            //  修复（R-01①）：取到第一行不够 —— 必须把结果集读尽（读到终止 EOF）再返回。
            //   否则残留的 EOF（以及多行时剩下的行）会留在连接上，被同一条连接上
            //   紧接着的 Exec 当成对它的应答（此前 Exec 就把残留 EOF 当成了"成功"）。
            return DrainResultSet(err);
        }

    private:
        SOCKET sock_ = INVALID_SOCKET;
        uint8_t seq_ = 0;

        // ── 包读写（MySQL 包 = 3 字节小端长度 + 1 字节序号 + 负载）
        bool RecvAll(uint8_t* buf, size_t n)
        {
            size_t got = 0;
            while (got < n)
            {
                int r = recv(sock_, (char*)buf + got, (int)(n - got), 0);
                if (r <= 0) return false;
                got += (size_t)r;
            }
            return true;
        }

        bool ReadPacket(std::vector<uint8_t>& out, std::string& err)
        {
            uint8_t hdr[4];
            if (!RecvAll(hdr, 4)) { err = "recv header failed/timeout"; return false; }
            uint32_t len = Rd24(hdr);
            seq_ = (uint8_t)(hdr[3] + 1);
            out.assign(len, 0);
            if (len > 0 && !RecvAll(out.data(), len)) { err = "recv payload failed"; return false; }
            return true;
        }

        // 修复（R-01①）配套：把当前结果集剩下的包读尽 ——
        //   其余数据行照单丢弃，直到终止 EOF（负载 < 9 字节的 0xFE）或 ERR。
        bool DrainResultSet(std::string& err)
        {
            for (;;)
            {
                std::vector<uint8_t> pkt;
                if (!ReadPacket(pkt, err)) return false;
                if (pkt.empty()) { err = "empty packet in result set"; return false; }
                if (pkt[0] == 0xFF) { err = "server error: " + ErrText(pkt); return false; }
                if (pkt[0] == 0xFE && pkt.size() < 9) return true;   // 终止 EOF：结果集读尽
                // 其余 = 数据行，继续丢弃
            }
        }

        bool WritePacket(const std::vector<uint8_t>& payload, std::string& err)
        {
            uint8_t hdr[4];
            uint32_t len = (uint32_t)payload.size();
            hdr[0] = (uint8_t)(len & 0xFF);
            hdr[1] = (uint8_t)((len >> 8) & 0xFF);
            hdr[2] = (uint8_t)((len >> 16) & 0xFF);
            hdr[3] = seq_;
            std::vector<uint8_t> buf;
            buf.reserve(4 + payload.size());
            buf.insert(buf.end(), hdr, hdr + 4);
            buf.insert(buf.end(), payload.begin(), payload.end());
            size_t sent = 0;
            while (sent < buf.size())
            {
                int r = send(sock_, (const char*)buf.data() + sent, (int)(buf.size() - sent), 0);
                if (r <= 0) { err = "send failed"; return false; }
                sent += (size_t)r;
            }
            seq_++;
            return true;
        }

        static std::string ErrText(const std::vector<uint8_t>& pkt)
        {
            if (pkt.size() < 3) return "(short err)";
            // ERR: 0xFF + errno(2) + '#' + sqlstate(5) + message
            size_t p = 3;
            if (pkt.size() > 3 && pkt[3] == '#') p += 6;
            if (p >= pkt.size()) return "(no message)";
            return std::string((const char*)pkt.data() + p, pkt.size() - p);
        }

        // length-encoded integer
        static bool ReadLenEnc(const std::vector<uint8_t>& p, size_t& pos, uint64_t& v)
        {
            if (pos >= p.size()) return false;
            uint8_t b = p[pos++];
            if (b < 0xFB) { v = b; return true; }
            if (b == 0xFB) { v = 0xFFFFFFFFFFFFFFFFULL; return true; }   // NULL
            if (b == 0xFC) { if (pos + 2 > p.size()) return false; v = Rd16(&p[pos]); pos += 2; return true; }
            if (b == 0xFD) { if (pos + 3 > p.size()) return false; v = Rd24(&p[pos]); pos += 3; return true; }
            if (b == 0xFE) { if (pos + 8 > p.size()) return false; v = 0; for (int i = 0; i < 8; ++i) v |= ((uint64_t)p[pos + i]) << (8 * i); pos += 8; return true; }
            return false;
        }

        static void WriteLenEnc(std::vector<uint8_t>& out, uint64_t v)
        {
            if (v < 251) { out.push_back((uint8_t)v); }
            else if (v < 65536) { out.push_back(0xFC); out.push_back((uint8_t)(v & 0xFF)); out.push_back((uint8_t)(v >> 8)); }
            else { out.push_back(0xFD); out.push_back((uint8_t)(v & 0xFF)); out.push_back((uint8_t)((v >> 8) & 0xFF)); out.push_back((uint8_t)((v >> 16) & 0xFF)); }
        }

        // ── 认证
        bool Handshake(const std::string& user, const std::string& pass,
                       const std::string& db, std::string& err, int* serverError)
        {
            std::vector<uint8_t> greet;
            if (!ReadPacket(greet, err)) return false;
            if (greet.empty() || greet[0] == 0xFF) { err = "server refused: " + ErrText(greet); return false; }
            DbGreeting::Result greeting;
            if (!DbGreeting::Parse(greet,greeting)) { err="invalid or unsupported greeting"; return false; }
            const uint32_t caps=greeting.capabilities;
            const std::vector<uint8_t>& scramble=greeting.scramble;
            const std::string& plugin=greeting.plugin;

            const uint32_t CLIENT_LONG_PASSWORD     = 0x00000001;
            const uint32_t CLIENT_CONNECT_WITH_DB   = 0x00000008;
            const uint32_t CLIENT_PROTOCOL_41       = 0x00000200;
            const uint32_t CLIENT_TRANSACTIONS      = 0x00002000;
            const uint32_t CLIENT_SECURE_CONNECTION = 0x00008000;
            const uint32_t CLIENT_PLUGIN_AUTH       = 0x00080000;

            uint32_t want = (CLIENT_LONG_PASSWORD | CLIENT_PROTOCOL_41 |
                             CLIENT_SECURE_CONNECTION | CLIENT_PLUGIN_AUTH |
                             CLIENT_TRANSACTIONS) & caps;
            if (!db.empty()) want |= (CLIENT_CONNECT_WITH_DB & caps);
            // The response encoder and terminal parser require protocol 4.1.
            // Pre-handshake ERR packets never supply a database bootstrap code.
            if (!(want & CLIENT_PROTOCOL_41)) { err="server lacks protocol 4.1"; return false; }

            // 认证串
            std::vector<uint8_t> authResp;
            std::string usePlugin = plugin.empty() ? "mysql_native_password" : plugin;
            if (!pass.empty())
            {
                if (usePlugin == "caching_sha2_password")
                {
                    // XOR(SHA256(pass), SHA256(SHA256(SHA256(pass)) + scramble))
                    std::vector<uint8_t> p1(pass.begin(), pass.end());
                    std::vector<uint8_t> h1, h2, h3;
                    if (!Sha256(p1, h1)) { err = "sha256 failed"; return false; }
                    if (!Sha256(h1, h2)) { err = "sha256 failed"; return false; }
                    std::vector<uint8_t> mix = h2;
                    mix.insert(mix.end(), scramble.begin(), scramble.end());
                    if (!Sha256(mix, h3)) { err = "sha256 failed"; return false; }
                    authResp.resize(h1.size());
                    for (size_t i = 0; i < h1.size(); ++i) authResp[i] = h1[i] ^ h3[i];
                }
                else
                {
                    // mysql_native_password：SHA1(pass) XOR SHA1(scramble + SHA1(SHA1(pass)))
                    usePlugin = "mysql_native_password";
                    std::vector<uint8_t> p1(pass.begin(), pass.end());
                    std::vector<uint8_t> h1, h2, h3;
                    if (!Sha1(p1, h1)) { err = "sha1 failed"; return false; }
                    if (!Sha1(h1, h2)) { err = "sha1 failed"; return false; }
                    std::vector<uint8_t> mix = scramble;
                    mix.insert(mix.end(), h2.begin(), h2.end());
                    if (!Sha1(mix, h3)) { err = "sha1 failed"; return false; }
                    authResp.resize(h1.size());
                    for (size_t i = 0; i < h1.size(); ++i) authResp[i] = h1[i] ^ h3[i];
                }
            }

            // 组装 HandshakeResponse41
            std::vector<uint8_t> r;
            auto push32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) r.push_back((uint8_t)((v >> (8 * i)) & 0xFF)); };
            auto push16 = [&](uint16_t v) { for (int i = 0; i < 2; ++i) r.push_back((uint8_t)((v >> (8 * i)) & 0xFF)); };
            push32(want);
            push32(16777215);                       // max packet
            r.push_back(0x21);                      // charset = utf8_general_ci
            for (int i = 0; i < 23; ++i) r.push_back(0);
            r.insert(r.end(), user.begin(), user.end());
            r.push_back(0);
            WriteLenEnc(r, authResp.size());
            r.insert(r.end(), authResp.begin(), authResp.end());
            if (want & CLIENT_CONNECT_WITH_DB)
            {
                r.insert(r.end(), db.begin(), db.end());
                r.push_back(0);
            }
            r.insert(r.end(), usePlugin.begin(), usePlugin.end());
            r.push_back(0);

            if (!WritePacket(r, err)) return false;

            auto finishAuth = [&](const std::vector<uint8_t>& packet) {
                int code=0; const auto result=DbAuthTerminal::Evaluate(packet,code,(want & CLIENT_PROTOCOL_41)!=0);
                if(result==DbAuthTerminal::Result::Ok) return true;
                if(result==DbAuthTerminal::Result::Error) { if(serverError) *serverError=code; err="auth failed: "+ErrText(packet); }
                else err="invalid auth terminal packet";
                return false;
            };
            auto fastAuthFinal = [&]() {
                std::vector<uint8_t> finalPacket;
                if(!ReadPacket(finalPacket,err))return false;
                return finishAuth(finalPacket);
            };
            std::vector<uint8_t> auth;
            if (!ReadPacket(auth, err)) return false;
            if (auth.empty()) { err = "empty auth reply"; return false; }
            if (auth[0] == 0x00 || auth[0] == 0xFF) return finishAuth(auth);
            if (auth[0] == 0xFE)
            {
                // AuthSwitchRequest：换插件重来（带上新的 scramble）
                if (auth.size() < 2) { err = "bad auth switch"; return false; }
                size_t q = 1;
                std::string newPlugin;
                while (q < auth.size() && auth[q] != 0) { newPlugin.push_back((char)auth[q]); ++q; }
                if (q >= auth.size() || newPlugin.empty()) { err="bad auth switch"; return false; }
                ++q;
                std::vector<uint8_t> newScr(auth.begin() + q, auth.end());
                while (!newScr.empty() && newScr.back() == 0) newScr.pop_back();

                std::vector<uint8_t> resp;
                if (!pass.empty())
                {
                    std::vector<uint8_t> p1(pass.begin(), pass.end());
                    if (newPlugin == "caching_sha2_password")
                    {
                        std::vector<uint8_t> h1, h2, h3;
                        Sha256(p1, h1); Sha256(h1, h2);
                        std::vector<uint8_t> mix = h2; mix.insert(mix.end(), newScr.begin(), newScr.end());
                        Sha256(mix, h3);
                        resp.resize(h1.size());
                        for (size_t i = 0; i < h1.size(); ++i) resp[i] = h1[i] ^ h3[i];
                    }
                    else
                    {
                        std::vector<uint8_t> h1, h2, h3;
                        Sha1(p1, h1); Sha1(h1, h2);
                        std::vector<uint8_t> mix = newScr; mix.insert(mix.end(), h2.begin(), h2.end());
                        Sha1(mix, h3);
                        resp.resize(h1.size());
                        for (size_t i = 0; i < h1.size(); ++i) resp[i] = h1[i] ^ h3[i];
                    }
                }
                if (!WritePacket(resp, err)) return false;
                std::vector<uint8_t> a2;
                if (!ReadPacket(a2, err)) return false;
                if (!a2.empty() && (a2[0] == 0x00 || a2[0] == 0xFF)) return finishAuth(a2);
                if (newPlugin == "caching_sha2_password" && a2.size() == 2 && a2[0] == 0x01 && a2[1] == 0x03) return fastAuthFinal();
                err = "auth incomplete (plugin=" + newPlugin + ")";
                return false;
            }
            if (auth[0] == 0x01)
            {
                // AuthMoreData：caching_sha2 的 0x03=快认证成功 / 0x04=需要完整认证（要 RSA 或 TLS）
                if (auth.size() == 2 && auth[1] == 0x03) return fastAuthFinal();
                err = "caching_sha2 full auth required (需 RSA/TLS) → 建议把该库账号改成 mysql_native_password";
                return false;
            }
            err = "unexpected auth packet";
            return false;
        }
    };
}
