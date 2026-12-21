#include "assets/web_fetch.hpp"

#include <fmt/format.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <mutex>

#if AVGEN_HAVE_CURL
#include <curl/curl.h>
#endif

namespace avgen::assets {

namespace {

bool inV4(std::uint32_t a, std::uint32_t net, int bits) {
    const std::uint32_t mask = bits == 0 ? 0u : ~0u << (32 - bits);
    return (a & mask) == (net & mask);
}

constexpr std::uint32_t v4(unsigned a, unsigned b, unsigned c, unsigned d) { return (a << 24) | (b << 16) | (c << 8) | d; }

// `a` in host order.
std::optional<std::string> blockedV4(std::uint32_t a) {
    struct Range {
        std::uint32_t net;
        int bits;
        const char* why;
    };
    static constexpr std::array<Range, 16> kRanges{{
        {v4(0, 0, 0, 0), 8, "unspecified"},
        {v4(10, 0, 0, 0), 8, "private"},
        {v4(100, 64, 0, 0), 10, "carrier-grade NAT"},
        {v4(127, 0, 0, 0), 8, "loopback"},
        {v4(169, 254, 0, 0), 16, "link-local (the cloud metadata address is here)"},
        {v4(172, 16, 0, 0), 12, "private"},
        {v4(192, 0, 0, 0), 24, "reserved"},
        {v4(192, 0, 2, 0), 24, "documentation"},
        {v4(192, 88, 99, 0), 24, "reserved"},
        {v4(192, 168, 0, 0), 16, "private"},
        {v4(198, 18, 0, 0), 15, "benchmarking"},
        {v4(198, 51, 100, 0), 24, "documentation"},
        {v4(203, 0, 113, 0), 24, "documentation"},
        {v4(224, 0, 0, 0), 4, "multicast"},
        {v4(240, 0, 0, 0), 4, "reserved"},
        {v4(255, 255, 255, 255), 32, "broadcast"},
    }};
    for (const Range& r : kRanges) {
        if (inV4(a, r.net, r.bits)) {
            return std::string(r.why);
        }
    }
    return std::nullopt;
}

std::uint32_t v4At(const std::uint8_t* b) {
    return (std::uint32_t(b[0]) << 24) | (std::uint32_t(b[1]) << 16) | (std::uint32_t(b[2]) << 8) | std::uint32_t(b[3]);
}

std::optional<std::string> blockedV6(const std::uint8_t* b) {
    const auto zeros = [&](int from, int to) {
        for (int i = from; i < to; ++i) {
            if (b[i] != 0) {
                return false;
            }
        }
        return true;
    };
    if (zeros(0, 16)) {
        return std::string("unspecified");
    }
    if (zeros(0, 15) && b[15] == 1) {
        return std::string("loopback");
    }
    // ::ffff:a.b.c.d (mapped) and ::a.b.c.d (the old compatible form): the IPv4 address decides.
    if (zeros(0, 10) && b[10] == 0xFF && b[11] == 0xFF) {
        return blockedV4(v4At(b + 12));
    }
    if (zeros(0, 12)) {
        return std::string("reserved");
    }
    // 64:ff9b::/96, NAT64: the embedded IPv4 address decides; 64:ff9b:1::/48 is a local NAT64 prefix.
    if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xFF && b[3] == 0x9B) {
        if (zeros(4, 12)) {
            return blockedV4(v4At(b + 12));
        }
        if (b[4] == 0x00 && b[5] == 0x01) {
            return std::string("private");
        }
    }
    if (b[0] == 0x01 && b[1] == 0x00 && zeros(2, 8)) {
        return std::string("reserved"); // 100::/64, discard
    }
    // 2001::/23: IETF protocol assignments, Teredo (2001::/32) among them: an address that tunnels elsewhere.
    if (b[0] == 0x20 && b[1] == 0x01 && b[2] < 0x02) {
        return std::string("reserved");
    }
    if (b[0] == 0x20 && b[1] == 0x01 && b[2] == 0x0D && b[3] == 0xB8) {
        return std::string("documentation");
    }
    // 2002::/16, 6to4: the IPv4 address in bytes 2-5 decides.
    if (b[0] == 0x20 && b[1] == 0x02) {
        return blockedV4(v4At(b + 2));
    }
    if ((b[0] & 0xFE) == 0xFC) {
        return std::string("private (unique local)");
    }
    if (b[0] == 0xFE && (b[1] & 0xC0) == 0x80) {
        return std::string("link-local");
    }
    if (b[0] == 0xFE && (b[1] & 0xC0) == 0xC0) {
        return std::string("private (site-local)");
    }
    if (b[0] == 0xFF) {
        return std::string("multicast");
    }
    return std::nullopt;
}

bool isLoopbackReason(const std::optional<std::string>& why) { return why && *why == "loopback"; }

WebFetchError error(std::string kind, std::string message) { return WebFetchError{std::move(kind), std::move(message)}; }

} // namespace

std::optional<std::string> blockedAddressReason(const sockaddr& address) {
    if (address.sa_family == AF_INET) {
        sockaddr_in in{};
        std::memcpy(&in, &address, sizeof in);
        return blockedV4(ntohl(in.sin_addr.s_addr));
    }
    if (address.sa_family == AF_INET6) {
        sockaddr_in6 in6{};
        std::memcpy(&in6, &address, sizeof in6);
        return blockedV6(in6.sin6_addr.s6_addr);
    }
    return std::string("not an internet address");
}

std::optional<std::string> blockedAddressTextReason(const std::string& text) {
    in_addr a4{};
    if (::inet_pton(AF_INET, text.c_str(), &a4) == 1) {
        return blockedV4(ntohl(a4.s_addr));
    }
    in6_addr a6{};
    if (::inet_pton(AF_INET6, text.c_str(), &a6) == 1) {
        return blockedV6(a6.s6_addr);
    }
    return std::nullopt;
}

#if AVGEN_HAVE_CURL

namespace {

void globalInit() {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

struct UrlParts {
    std::string scheme;
    std::string host;
    bool credentials = false;
};

std::optional<UrlParts> parseUrl(const std::string& url) {
    CURLU* h = curl_url();
    if (h == nullptr) {
        return std::nullopt;
    }
    std::optional<UrlParts> out;
    // CURLU_NON_SUPPORT_SCHEME: parse any scheme, so the refusal can name it.
    if (curl_url_set(h, CURLUPART_URL, url.c_str(), CURLU_NON_SUPPORT_SCHEME) == CURLUE_OK) {
        UrlParts p;
        char* part = nullptr;
        if (curl_url_get(h, CURLUPART_SCHEME, &part, 0) == CURLUE_OK && part != nullptr) {
            p.scheme = part;
            curl_free(part);
        }
        part = nullptr;
        if (curl_url_get(h, CURLUPART_HOST, &part, 0) == CURLUE_OK && part != nullptr) {
            p.host = part;
            curl_free(part);
        }
        for (const CURLUPart which : {CURLUPART_USER, CURLUPART_PASSWORD, CURLUPART_OPTIONS}) {
            part = nullptr;
            if (curl_url_get(h, which, &part, 0) == CURLUE_OK && part != nullptr) {
                p.credentials = true;
                curl_free(part);
            }
        }
        out = std::move(p);
    }
    curl_url_cleanup(h);
    return out;
}

struct Transfer {
    const WebFetchPolicy* policy = nullptr;
    const std::function<bool()>* cancelled = nullptr;
    std::vector<std::uint8_t>* body = nullptr;
    bool tooLarge = false;
    bool wasCancelled = false;
    std::string refusedAddress; // set when the open-socket check refused a connection
};

curl_socket_t openSocket(void* clientp, curlsocktype purpose, curl_sockaddr* address) {
    auto* t = static_cast<Transfer*>(clientp);
    if (purpose != CURLSOCKTYPE_IPCXN || address == nullptr) {
        t->refusedAddress = "not an internet connection";
        return CURL_SOCKET_BAD;
    }
    const auto why = blockedAddressReason(address->addr);
    if (why && !(t->policy->allowLoopback && isLoopbackReason(why))) {
        char text[INET6_ADDRSTRLEN] = {};
        if (address->family == AF_INET) {
            ::inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(&address->addr)->sin_addr, text, sizeof text);
        } else if (address->family == AF_INET6) {
            ::inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6*>(&address->addr)->sin6_addr, text, sizeof text);
        }
        t->refusedAddress = fmt::format("{} is {}", text, *why);
        return CURL_SOCKET_BAD;
    }
    return ::socket(address->family, address->socktype, address->protocol);
}

std::size_t writeBody(char* data, std::size_t size, std::size_t count, void* clientp) {
    auto* t = static_cast<Transfer*>(clientp);
    const std::size_t n = size * count;
    if (t->body->size() + n > t->policy->maxBytes) {
        t->tooLarge = true;
        return 0; // aborts the transfer
    }
    t->body->insert(t->body->end(), reinterpret_cast<const std::uint8_t*>(data), reinterpret_cast<const std::uint8_t*>(data) + n);
    return n;
}

int progress(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* t = static_cast<Transfer*>(clientp);
    if (*t->cancelled && (*t->cancelled)()) {
        t->wasCancelled = true;
        return 1;
    }
    return 0;
}

std::string megabytes(std::size_t bytes) { return fmt::format("{:.0f} MB", static_cast<double>(bytes) / (1024.0 * 1024.0)); }

} // namespace

std::optional<WebFetchError> checkWebUrl(const std::string& url, const WebFetchPolicy& policy) {
    if (url.empty() || url.size() > 8192) {
        return error("invalid-url", "the URL is empty or longer than 8,192 characters");
    }
    for (const char c : url) {
        if (static_cast<unsigned char>(c) < 0x21 || c == 0x7F) {
            return error("invalid-url", "the URL contains a space or a control character");
        }
    }
    // The scheme as written ("data:", "javascript:" have no "//", which curl's parser will not take): anything but https
    // is refused by name before parsing.
    if (const std::size_t colon = url.find(':'); colon != std::string::npos && colon > 0) {
        std::string written = url.substr(0, colon);
        const bool schemeLike = std::isalpha(static_cast<unsigned char>(written[0])) != 0 &&
                                std::all_of(written.begin(), written.end(), [](char c) {
                                    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '+' || c == '-' || c == '.';
                                });
        for (char& c : written) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (schemeLike && written != "https") {
            return error("scheme", fmt::format("only https URLs are fetched, not {}:", written));
        }
    }
    const auto parts = parseUrl(url);
    if (!parts) {
        return error("invalid-url", fmt::format("'{}' is not a URL", url));
    }
    std::string scheme = parts->scheme;
    for (char& c : scheme) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (scheme != "https") {
        return error("scheme", fmt::format("only https URLs are fetched, not {}:", scheme.empty() ? "(none)" : scheme));
    }
    if (parts->credentials) {
        return error("credentials", "the URL carries a user name or password; none is ever sent");
    }
    std::string host = parts->host;
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        host = host.substr(1, host.size() - 2);
    }
    if (host.empty()) {
        return error("invalid-url", "the URL has no host");
    }
    if (const auto why = blockedAddressTextReason(host); why && !(policy.allowLoopback && isLoopbackReason(why))) {
        return error("address", fmt::format("{} is {}: only public addresses are fetched", host, *why));
    }
    if (!policy.allowedHosts.empty()) {
        const auto lowered = [](std::string text) {
            for (char& c : text) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return text;
        };
        const std::string wanted = lowered(host);
        const bool listed = std::any_of(policy.allowedHosts.begin(), policy.allowedHosts.end(),
                                        [&](const std::string& allowed) { return lowered(allowed) == wanted; });
        if (!listed) {
            std::string all;
            for (const std::string& a : policy.allowedHosts) {
                all += (all.empty() ? "" : ", ") + a;
            }
            return error("host", fmt::format("{} is not one of the sites this tool fetches from ({})", host, all));
        }
    }
    return std::nullopt;
}

std::optional<WebFetchError> fetchWeb(const std::string& url, const WebFetchPolicy& policy,
                                      const std::function<bool()>& cancelled, WebFetchResult& out) {
    globalInit();
    out = WebFetchResult{};
    std::string current = url;
    const auto deadline = std::chrono::steady_clock::now() + policy.totalTimeout;
    for (int hop = 0;; ++hop) {
        if (auto bad = checkWebUrl(current, policy)) {
            if (hop > 0) {
                if (bad->kind == "scheme") {
                    // https -> http (or anything else) is a downgrade, refused whatever the first URL was.
                    bad->kind = "redirect";
                    bad->message = fmt::format("a redirect tried to leave https for {}: refused", current);
                } else {
                    bad->message = fmt::format("a redirect led to {}: {}", current, bad->message);
                }
            }
            return bad;
        }
        const auto left = std::chrono::duration_cast<std::chrono::seconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            return error("timeout", fmt::format("the fetch took longer than {} s", policy.totalTimeout.count()));
        }
        CURL* curl = curl_easy_init();
        if (curl == nullptr) {
            return error("unavailable", "the system's networking library could not start");
        }
        std::vector<std::uint8_t> body;
        Transfer t;
        t.policy = &policy;
        t.cancelled = &cancelled;
        t.body = &body;
        curl_slist* pinned = nullptr;
        for (const std::string& p : policy.pinnedNames) {
            pinned = curl_slist_append(pinned, p.c_str());
        }
        curl_easy_setopt(curl, CURLOPT_URL, current.c_str());
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L); // each hop is checked here
        curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, openSocket);
        curl_easy_setopt(curl, CURLOPT_OPENSOCKETDATA, &t);
        curl_easy_setopt(curl, CURLOPT_PROXY, "");    // never a proxy, whatever the environment says
        curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
        curl_easy_setopt(curl, CURLOPT_NETRC, static_cast<long>(CURL_NETRC_IGNORED));
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, static_cast<long>(CURLAUTH_NONE));
        curl_easy_setopt(curl, CURLOPT_USERAGENT, kWebFetchUserAgent);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, static_cast<long>(policy.connectTimeout.count()));
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(left.count()));
        curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(policy.maxBytes));
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeBody);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &t);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &t);
        if (!policy.extraCaFile.empty()) {
            curl_easy_setopt(curl, CURLOPT_CAINFO, policy.extraCaFile.c_str());
        }
        if (pinned != nullptr) {
            curl_easy_setopt(curl, CURLOPT_RESOLVE, pinned);
        }
        const CURLcode code = curl_easy_perform(curl);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        char* location = nullptr;
        curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &location);
        const std::string next = location != nullptr ? location : "";
        char* type = nullptr;
        curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &type);
        const std::string contentType = type != nullptr ? type : "";
        char* ip = nullptr;
        curl_easy_getinfo(curl, CURLINFO_PRIMARY_IP, &ip);
        const std::string primary = ip != nullptr ? ip : "";
        curl_easy_cleanup(curl);
        curl_slist_free_all(pinned);

        if (t.wasCancelled) {
            return error("cancelled", "the fetch was cancelled");
        }
        if (!t.refusedAddress.empty()) {
            return error("address", fmt::format("{}{}: only public addresses are fetched",
                                                hop > 0 ? fmt::format("a redirect led to {}, and ", current) : std::string(),
                                                t.refusedAddress));
        }
        if (t.tooLarge || code == CURLE_FILESIZE_EXCEEDED) {
            return error("too-large", fmt::format("the file is larger than {}", megabytes(policy.maxBytes)));
        }
        if (code == CURLE_OPERATION_TIMEDOUT) {
            return error("timeout", fmt::format("the server did not answer in time ({} s to connect, {} s in all)",
                                                policy.connectTimeout.count(), policy.totalTimeout.count()));
        }
        if (code != CURLE_OK) {
            return error("network", fmt::format("could not fetch {}: {}", current, curl_easy_strerror(code)));
        }
        // Belt and braces: the address the transfer actually used, classified again.
        if (const auto why = blockedAddressTextReason(primary); why && !(policy.allowLoopback && isLoopbackReason(why))) {
            return error("address", fmt::format("{} is {}: only public addresses are fetched", primary, *why));
        }
        if (status >= 300 && status < 400 && status != 304) {
            if (next.empty()) {
                return error("redirect", fmt::format("the server answered {} without saying where to", status));
            }
            if (hop >= policy.maxRedirects) {
                return error("redirect", fmt::format("more than {} redirects", policy.maxRedirects));
            }
            out.redirects.push_back(next);
            current = next;
            continue;
        }
        if (status < 200 || status >= 300) {
            return error("http", fmt::format("the server answered {} for {}", status, current));
        }
        out.body = std::move(body);
        out.finalUrl = current;
        out.contentType = contentType;
        return std::nullopt;
    }
}

#else

std::optional<WebFetchError> checkWebUrl(const std::string&, const WebFetchPolicy&) {
    return error("unavailable", "this build of AV Gen cannot fetch from the web");
}

std::optional<WebFetchError> fetchWeb(const std::string&, const WebFetchPolicy&, const std::function<bool()>&,
                                      WebFetchResult& out) {
    out = WebFetchResult{};
    return error("unavailable", "this build of AV Gen cannot fetch from the web");
}

#endif

} // namespace avgen::assets
