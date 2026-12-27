// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * namisapd — Store SAP-200 (Mescal) & KBSYNC daemon for NamiOS (USR-20).
 *
 * Adapted in part from tiann/iauth src/idroid_anisetted.mm (GPL-3.0-or-later, see
 * CREDITS.md and LICENSE.GPL-3.0), December 2026.
 *
 * Replaces the x86-64 Unicorn sapd-ios + out-of-band macOS CoreFP assets with
 * native arm64 MIT apple-auth v0.1.3 + Apache-2.0 MbedTLS 3.6.2. Zero Apple
 * binaries, instant startup, <10 MB RSS, and real KBSYNC generation.
 *
 * Loopback HTTP on 127.0.0.1:8099 (drop-in wire-compatible with sapd-ios):
 *   GET  /health                          -> JSON status
 *   POST /sign  (alias /v1/mescal-sign)   -> binary body -> binary SAP-200 sig
 *   GET  /kbsync?dsid=<u64>[&guid=<hex>]  -> JSON {ok, kbsync (b64), bytes, dsid, guid}
 *   GET  /kbsync.bin?dsid=<u64>[&guid=..] -> raw binary KBSYNC bytes
 *   POST /sap-reset                       -> drop cached SAP session
 *
 * CLI:
 *   namisapd [serve] [--port N]           -> run loopback HTTP server (default 8099)
 *   namisapd --test-once                  -> live SAP-200 handshake + sign + KBSYNC check
 */

#import <Foundation/Foundation.h>

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <apple_auth/core.hpp>
#include <apple_auth/store_core.hpp>

namespace {

constexpr uint16_t kDefaultPort = 8099;
constexpr const char *kDefaultGuidHex = "021122334455";
constexpr const char *kStoreUserAgent =
    "MacAppStore/3.0 TestFlight/4.4.0 (Macintosh; OS X 13.1; 22C65) AppleWebKit/8614.3.7.1.5 AMS/1 (dt:1)";
constexpr const char *kBagUrl = "https://init.itunes.apple.com/bag.xml?ix=6";
constexpr const char *kFallbackCertUrl = "https://s.mzstatic.com/sap/setupCert.plist";
constexpr const char *kFallbackSetupUrl = "https://fpinit.itunes.apple.com/v1/signSapSetup/legacy";
constexpr size_t kMaxRequestBytes = 4 * 1024 * 1024;

std::atomic<bool> g_stop{false};
std::atomic<int> g_listen_fd{-1};

void on_signal(int) {
    g_stop.store(true);
    int fd = g_listen_fd.exchange(-1);
    if (fd >= 0) close(fd);
}

void logf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void logf(const char *fmt, ...) {
    struct timeval tv {};
    gettimeofday(&tv, nullptr);
    struct tm tm {};
    localtime_r(&tv.tv_sec, &tm);
    char ts[32];
    snprintf(ts, sizeof(ts), "%02d:%02d:%02d.%03d",
             tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000));
    fprintf(stderr, "[%s] namisapd: ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

uint64_t mono_ms() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

bool parse_hex(const std::string &hex, std::vector<uint8_t> &out) {
    out.clear();
    if (hex.empty() || (hex.size() % 2) != 0) return false;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        auto nibble = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        int hi = nibble(hex[i]);
        int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            out.clear();
            return false;
        }
        out.push_back((uint8_t)((hi << 4) | lo));
    }
    return true;
}

std::string read_default_guid() {
    const char *env = getenv("SAP_HARDWARE_ID_HEX");
    if (env && *env) {
        std::vector<uint8_t> b;
        if (parse_hex(env, b) && (b.size() == 6 || b.size() == 20)) return env;
    }
    FILE *f = fopen("/var/local/scratch/sapd/guid_override", "r");
    if (f) {
        char buf[64] = {};
        if (fgets(buf, sizeof(buf), f)) {
            std::string s(buf);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) {
                s.pop_back();
            }
            std::vector<uint8_t> b;
            if (parse_hex(s, b) && (b.size() == 6 || b.size() == 20)) {
                fclose(f);
                return s;
            }
        }
        fclose(f);
    }
    return kDefaultGuidHex;
}

NSURLSession *shared_https_session() {
    static NSURLSession *s = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.URLCache = nil;
        cfg.HTTPCookieStorage = nil;
        cfg.timeoutIntervalForRequest = 20.0;
        cfg.timeoutIntervalForResource = 25.0;
        s = [NSURLSession sessionWithConfiguration:cfg];
    });
    return s;
}

NSData *sync_https(NSString *method, NSString *urlStr, NSDictionary<NSString *, NSString *> *hdrs,
                   NSData *body, long *statusOut, std::string *errOut) {
    NSURL *url = [NSURL URLWithString:urlStr];
    if (!url) {
        if (errOut) *errOut = "invalid URL";
        return nil;
    }
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:url];
    req.HTTPMethod = method;
    req.timeoutInterval = 20.0;
    if (body) req.HTTPBody = body;
    for (NSString *k in hdrs) {
        [req setValue:hdrs[k] forHTTPHeaderField:k];
    }

    __block NSData *respData = nil;
    __block long respStatus = 0;
    __block NSString *respErr = nil;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);

    [[shared_https_session() dataTaskWithRequest:req
                               completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
        if ([resp isKindOfClass:[NSHTTPURLResponse class]]) {
            respStatus = (long)((NSHTTPURLResponse *)resp).statusCode;
        }
        if (err) {
            respErr = err.localizedDescription ?: err.description;
        } else {
            respData = [data copy];
        }
        dispatch_semaphore_signal(sem);
    }] resume];

    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 25LL * NSEC_PER_SEC)) != 0) {
        if (errOut) *errOut = "HTTPS timeout";
        return nil;
    }
    if (statusOut) *statusOut = respStatus;
    if (respErr) {
        if (errOut) *errOut = respErr.UTF8String ?: "HTTPS error";
        return nil;
    }
    return respData;
}

NSDictionary *parse_plist_dict(NSData *data, std::string *errOut) {
    if (!data || data.length == 0) {
        if (errOut) *errOut = "empty plist";
        return nil;
    }
    NSError *err = nil;
    id obj = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:&err];
    if (![obj isKindOfClass:[NSDictionary class]]) {
        if (errOut) *errOut = err ? (err.localizedDescription.UTF8String ?: "plist error") : "plist root not dict";
        return nil;
    }
    return (NSDictionary *)obj;
}

NSData *extract_binary_field(NSDictionary *dict, NSString *key) {
    id v = dict[key];
    if ([v isKindOfClass:[NSData class]]) return (NSData *)v;
    if ([v isKindOfClass:[NSString class]]) {
        return [[NSData alloc] initWithBase64EncodedString:(NSString *)v
                                                   options:NSDataBase64DecodingIgnoreUnknownCharacters];
    }
    return nil;
}

NSData *encode_xml_plist(NSDictionary *dict) {
    return [NSPropertyListSerialization dataWithPropertyList:dict
                                                      format:NSPropertyListXMLFormat_v1_0
                                                     options:0
                                                       error:nil];
}

class SapEngine {
  public:
    SapEngine() : default_guid_(read_default_guid()) {}

    bool sign(const uint8_t *data, size_t len, std::vector<uint8_t> &sig_out, std::string *err_out) {
        std::lock_guard<std::mutex> lk(mu_);
        for (int attempt = 0; attempt < 2; attempt++) {
            if (!sap_ || !sap_->ready()) {
                if (!prepare_sap_locked(err_out)) return false;
            }
            try {
                auto sig = sap_->sign(apple_auth::ByteView(data, len));
                sig_out.assign(sig.begin(), sig.end());
                uint64_t n = ++sap_hits_;
                if (n <= 10 || (n % 50) == 0) {
                    logf("SAP sign #%llu in=%zu -> sig=%zu",
                         (unsigned long long)n, len, sig_out.size());
                }
                return true;
            } catch (const std::exception &e) {
                logf("SAP sign failed (attempt %d): %s -> resetting session", attempt + 1, e.what());
                sap_.reset();
                if (err_out) *err_out = e.what();
            }
        }
        return false;
    }

    bool kbsync(uint64_t dsid, const std::string &guid_opt,
                std::vector<uint8_t> &pkt_out, std::string &used_guid, std::string *err_out) {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<uint8_t> hw;
        used_guid = guid_opt.empty() ? default_guid_ : guid_opt;
        if (!parse_hex(used_guid, hw) || (hw.size() != 6 && hw.size() != 20)) {
            used_guid = default_guid_;
            if (!parse_hex(used_guid, hw) || (hw.size() != 6 && hw.size() != 20)) {
                if (err_out) *err_out = "invalid hardware guid";
                return false;
            }
        }
        try {
            auto pkt = apple_auth::generate_kbsync(dsid, apple_auth::ByteView(hw.data(), hw.size()));
            pkt_out.assign(pkt.begin(), pkt.end());
            uint64_t n = ++kbsync_hits_;
            if (n <= 10 || (n % 50) == 0) {
                logf("KBSYNC #%llu dsid=%llu guid=%s -> %zu bytes",
                     (unsigned long long)n, (unsigned long long)dsid, used_guid.c_str(), pkt_out.size());
            }
            return true;
        } catch (const std::exception &e) {
            if (err_out) *err_out = e.what();
            return false;
        }
    }

    void reset_sap() {
        std::lock_guard<std::mutex> lk(mu_);
        sap_.reset();
        logf("SAP session reset");
    }

    std::string health_json() {
        std::lock_guard<std::mutex> lk(mu_);
        bool ready = (sap_ && sap_->ready());
        char buf[512];
        snprintf(buf, sizeof(buf),
                 "{\"ok\":true,\"engine\":\"apple-auth\",\"version\":\"%s\","
                 "\"sap_ready\":%s,\"sap_hits\":%llu,\"kbsync_hits\":%llu,\"guid\":\"%s\"}\n",
                 apple_auth::version(),
                 ready ? "true" : "false",
                 (unsigned long long)sap_hits_,
                 (unsigned long long)kbsync_hits_,
                 default_guid_.c_str());
        return buf;
    }

    const std::string &default_guid() const { return default_guid_; }

  private:
    bool prepare_sap_locked(std::string *err_out) {
        uint64_t t0 = mono_ms();
        NSString *ua = [NSString stringWithUTF8String:kStoreUserAgent];
        NSDictionary<NSString *, NSString *> *hdrs = @{ @"User-Agent": ua };

        NSString *certUrl = [NSString stringWithUTF8String:kFallbackCertUrl];
        NSString *setupUrl = [NSString stringWithUTF8String:kFallbackSetupUrl];

        long st = 0;
        std::string herr;
        NSData *bagData = sync_https(@"GET", [NSString stringWithUTF8String:kBagUrl], hdrs, nil, &st, &herr);
        if (bagData && st == 200) {
            NSDictionary *bag = parse_plist_dict(bagData, nullptr);
            if ([bag[@"sign-sap-setup-cert"] isKindOfClass:[NSString class]] &&
                ((NSString *)bag[@"sign-sap-setup-cert"]).length > 0) {
                certUrl = bag[@"sign-sap-setup-cert"];
            }
            if ([bag[@"sign-sap-setup"] isKindOfClass:[NSString class]] &&
                ((NSString *)bag[@"sign-sap-setup"]).length > 0) {
                setupUrl = bag[@"sign-sap-setup"];
            }
        } else {
            logf("bag.xml fetch HTTP %ld (%s), using fallback SAP URLs", st, herr.c_str());
        }

        herr.clear();
        NSData *certResp = sync_https(@"GET", certUrl, hdrs, nil, &st, &herr);
        if (!certResp || st != 200) {
            std::string msg = "SAP cert fetch failed: HTTP " + std::to_string(st) + " " + herr;
            logf("ERROR %s", msg.c_str());
            if (err_out) *err_out = msg;
            return false;
        }
        NSDictionary *certDoc = parse_plist_dict(certResp, &herr);
        NSData *certBytes = certDoc ? extract_binary_field(certDoc, @"sign-sap-setup-cert") : nil;
        if (!certBytes || certBytes.length == 0) {
            std::string msg = "SAP cert missing sign-sap-setup-cert: " + herr;
            logf("ERROR %s", msg.c_str());
            if (err_out) *err_out = msg;
            return false;
        }

        try {
            auto pending = std::make_unique<apple_auth::SapSession>(
                apple_auth::ByteView((const uint8_t *)certBytes.bytes, certBytes.length),
                apple_auth::SapPlatform::macos);
            auto reqView = pending->request();
            NSData *reqBuf = [NSData dataWithBytes:reqView.data() length:reqView.size()];
            NSData *setupBody = encode_xml_plist(@{ @"sign-sap-setup-buffer": reqBuf });
            NSDictionary<NSString *, NSString *> *setupHdrs = @{
                @"User-Agent": ua,
                @"Content-Type": @"application/x-plist",
            };
            herr.clear();
            NSData *setupResp = sync_https(@"POST", setupUrl, setupHdrs, setupBody, &st, &herr);
            if (!setupResp || st != 200) {
                std::string msg = "SAP setup failed: HTTP " + std::to_string(st) + " " + herr;
                logf("ERROR %s", msg.c_str());
                if (err_out) *err_out = msg;
                return false;
            }
            NSDictionary *setupDoc = parse_plist_dict(setupResp, &herr);
            NSData *replyBuf = setupDoc ? extract_binary_field(setupDoc, @"sign-sap-setup-buffer") : nil;
            if (!replyBuf || replyBuf.length == 0) {
                std::string msg = "SAP setup missing sign-sap-setup-buffer: " + herr;
                logf("ERROR %s", msg.c_str());
                if (err_out) *err_out = msg;
                return false;
            }
            pending->finish(apple_auth::ByteView((const uint8_t *)replyBuf.bytes, replyBuf.length));
            sap_ = std::move(pending);
            logf("SAP-200 session ready in %llu ms (cert=%lu B, setup=%lu B)",
                 (unsigned long long)(mono_ms() - t0),
                 (unsigned long)certBytes.length,
                 (unsigned long)replyBuf.length);
            return true;
        } catch (const std::exception &e) {
            std::string msg = std::string("SapSession exception: ") + e.what();
            logf("ERROR %s", msg.c_str());
            if (err_out) *err_out = msg;
            return false;
        }
    }

    std::mutex mu_;
    std::unique_ptr<apple_auth::SapSession> sap_;
    std::string default_guid_;
    uint64_t sap_hits_ = 0;
    uint64_t kbsync_hits_ = 0;
};

/* --- Minimal loopback HTTP/1.1 server --- */

bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

void send_http(int fd, int code, const char *status, const char *ctype,
               const void *body, size_t len) {
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 %d %s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n\r\n",
                        code, status, ctype, len);
    if (hlen > 0) write_all(fd, hdr, (size_t)hlen);
    if (len > 0 && body) write_all(fd, body, len);
}

void send_json_err(int fd, int code, const char *status, const std::string &msg) {
    std::string clean;
    clean.reserve(msg.size());
    for (char c : msg) {
        if (c == '"' || c == '\\') clean.push_back('\\');
        if (c >= 0x20 && c < 0x7f) clean.push_back(c);
    }
    std::string body = "{\"ok\":false,\"error\":\"" + clean + "\"}\n";
    send_http(fd, code, status, "application/json", body.data(), body.size());
}

std::string query_param(const std::string &query, const std::string &key) {
    size_t pos = 0;
    while (pos < query.size()) {
        size_t amp = query.find('&', pos);
        std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        size_t eq = pair.find('=');
        if (eq != std::string::npos && pair.substr(0, eq) == key) {
            return pair.substr(eq + 1);
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return {};
}

void handle_client(int fd, SapEngine *engine) {
    @autoreleasepool {
        struct timeval tv { 15, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        std::string buf;
        buf.reserve(4096);
        size_t hdr_end = std::string::npos;
        size_t content_len = 0;
        char chunk[4096];

        while (true) {
            ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
            if (n < 0) {
                if (errno == EINTR) continue;
                close(fd);
                return;
            }
            if (n == 0) break;
            buf.append(chunk, (size_t)n);
            if (buf.size() > kMaxRequestBytes) {
                send_json_err(fd, 413, "Payload Too Large", "body too large");
                close(fd);
                return;
            }
            if (hdr_end == std::string::npos) {
                hdr_end = buf.find("\r\n\r\n");
                if (hdr_end != std::string::npos) {
                    std::string hdrs = buf.substr(0, hdr_end);
                    size_t pos = 0;
                    while (pos < hdrs.size()) {
                        size_t nl = hdrs.find("\r\n", pos);
                        std::string line = hdrs.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
                        if (line.size() > 15 && strncasecmp(line.c_str(), "Content-Length:", 15) == 0) {
                            content_len = (size_t)strtoull(line.c_str() + 15, nullptr, 10);
                        }
                        if (nl == std::string::npos) break;
                        pos = nl + 2;
                    }
                    if (content_len > kMaxRequestBytes) {
                        send_json_err(fd, 413, "Payload Too Large", "content-length too large");
                        close(fd);
                        return;
                    }
                }
            }
            if (hdr_end != std::string::npos && buf.size() >= hdr_end + 4 + content_len) {
                break;
            }
        }

        if (hdr_end == std::string::npos) {
            close(fd);
            return;
        }

        size_t first_nl = buf.find("\r\n");
        std::string req_line = buf.substr(0, first_nl);
        size_t sp1 = req_line.find(' ');
        size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req_line.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos) {
            send_json_err(fd, 400, "Bad Request", "malformed request line");
            close(fd);
            return;
        }
        std::string method = req_line.substr(0, sp1);
        std::string target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
        std::string path = target;
        std::string query;
        size_t qpos = target.find('?');
        if (qpos != std::string::npos) {
            path = target.substr(0, qpos);
            query = target.substr(qpos + 1);
        }

        const uint8_t *body_ptr = (const uint8_t *)buf.data() + hdr_end + 4;
        size_t body_len = std::min(content_len, buf.size() - (hdr_end + 4));

        if (method == "GET" && path == "/health") {
            std::string j = engine->health_json();
            send_http(fd, 200, "OK", "application/json", j.data(), j.size());
        } else if (method == "POST" && (path == "/sign" || path == "/v1/mescal-sign")) {
            std::vector<uint8_t> sig;
            std::string err;
            if (engine->sign(body_ptr, body_len, sig, &err)) {
                send_http(fd, 200, "OK", "application/octet-stream", sig.data(), sig.size());
            } else {
                send_json_err(fd, 502, "Bad Gateway", err.empty() ? "sap sign failed" : err);
            }
        } else if ((method == "GET" || method == "POST") && (path == "/kbsync" || path == "/kbsync.bin")) {
            std::string dsid_str = query_param(query, "dsid");
            std::string guid_str = query_param(query, "guid");
            if (dsid_str.empty()) {
                send_json_err(fd, 400, "Bad Request", "missing dsid query parameter");
            } else {
                char *endp = nullptr;
                uint64_t dsid = strtoull(dsid_str.c_str(), &endp, 10);
                if (!endp || *endp != '\0' || dsid == 0) {
                    send_json_err(fd, 400, "Bad Request", "invalid dsid");
                } else {
                    std::vector<uint8_t> pkt;
                    std::string used_guid, err;
                    if (!engine->kbsync(dsid, guid_str, pkt, used_guid, &err)) {
                        send_json_err(fd, 500, "Internal Server Error", err.empty() ? "kbsync failed" : err);
                    } else if (path == "/kbsync.bin") {
                        send_http(fd, 200, "OK", "application/octet-stream", pkt.data(), pkt.size());
                    } else {
                        std::string b64 = apple_auth::base64(apple_auth::ByteView(pkt.data(), pkt.size()));
                        char hdrbuf[256];
                        snprintf(hdrbuf, sizeof(hdrbuf),
                                 "{\"ok\":true,\"bytes\":%zu,\"dsid\":\"%llu\",\"guid\":\"%s\",\"kbsync\":\"",
                                 pkt.size(), (unsigned long long)dsid, used_guid.c_str());
                        std::string j = std::string(hdrbuf) + b64 + "\"}\n";
                        send_http(fd, 200, "OK", "application/json", j.data(), j.size());
                    }
                }
            }
        } else if (method == "POST" && path == "/sap-reset") {
            engine->reset_sap();
            const char *ok = "{\"ok\":true}\n";
            send_http(fd, 200, "OK", "application/json", ok, strlen(ok));
        } else {
            send_json_err(fd, 404, "Not Found", "unknown endpoint");
        }
        close(fd);
    }
}

} // namespace

extern "C" int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t buffersize);
#define MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES 7
#define MEMORYSTATUS_MEMLIMIT_ATTR_FATAL         0x1

struct nami_memlimit_props_t {
    int32_t  memlimit_active;
    uint32_t memlimit_active_attr;
    int32_t  memlimit_inactive;
    uint32_t memlimit_inactive_attr;
};

int main(int argc, char **argv) {
    nami_memlimit_props_t mp = {
        64, MEMORYSTATUS_MEMLIMIT_ATTR_FATAL,
        64, MEMORYSTATUS_MEMLIMIT_ATTR_FATAL,
    };
    (void)memorystatus_control(MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES, getpid(), 0, &mp, sizeof(mp));

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    uint16_t port = kDefaultPort;
    if (const char *ep = getenv("NAMISAPD_PORT")) {
        int p = atoi(ep);
        if (p > 0 && p <= 65535) port = (uint16_t)p;
    }

    bool test_once = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--test-once") == 0) {
            test_once = true;
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p > 0 && p <= 65535) port = (uint16_t)p;
        } else if (strcmp(argv[i], "serve") == 0) {
            /* launchd / sapd-ios CLI compatibility */
        }
    }

    @autoreleasepool {
        SapEngine engine;

        if (test_once) {
            uint64_t t0 = mono_ms();
            const char *sample = "namisapd-sap200-selftest";
            std::vector<uint8_t> sig;
            std::string err;
            if (!engine.sign((const uint8_t *)sample, strlen(sample), sig, &err)) {
                fprintf(stderr, "namisapd --test-once FAILED (SAP): %s\n", err.c_str());
                return 1;
            }
            uint64_t t_sap = mono_ms() - t0;

            std::vector<uint8_t> kb;
            std::string used_guid;
            if (!engine.kbsync(123456789ULL, "", kb, used_guid, &err)) {
                fprintf(stderr, "namisapd --test-once FAILED (KBSYNC): %s\n", err.c_str());
                return 2;
            }
            printf("namisapd --test-once OK: engine=apple-auth-%s sap_ms=%llu sig=%zu B kbsync=%zu B guid=%s\n",
                   apple_auth::version(), (unsigned long long)t_sap, sig.size(), kb.size(), used_guid.c_str());
            return 0;
        }

        int lfd = socket(AF_INET, SOCK_STREAM, 0);
        if (lfd < 0) {
            logf("socket() failed: %s", strerror(errno));
            return 1;
        }
        int one = 1;
        setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        struct sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            logf("bind(127.0.0.1:%u) failed: %s", (unsigned)port, strerror(errno));
            close(lfd);
            return 1;
        }
        if (listen(lfd, 32) != 0) {
            logf("listen() failed: %s", strerror(errno));
            close(lfd);
            return 1;
        }
        g_listen_fd.store(lfd);
        logf("listening on 127.0.0.1:%u (apple-auth %s, guid=%s)",
             (unsigned)port, apple_auth::version(), engine.default_guid().c_str());

        while (!g_stop.load()) {
            struct sockaddr_in peer {};
            socklen_t plen = sizeof(peer);
            int cfd = accept(lfd, (struct sockaddr *)&peer, &plen);
            if (cfd < 0) {
                if (errno == EINTR) continue;
                if (g_stop.load()) break;
                usleep(50000);
                continue;
            }
            std::thread(handle_client, cfd, &engine).detach();
        }

        int fd = g_listen_fd.exchange(-1);
        if (fd >= 0) close(fd);
        logf("shutting down cleanly");
    }
    return 0;
}
