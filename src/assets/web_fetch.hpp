#pragma once

// Fetching one file from the web for a project's references (ADR-3102: reference.fetch_image, and reference.fetch_file
// for models and animation files).
//
// The web is the one place AV Gen reaches outside the machine on an agent's word, so every rule here is a refusal by
// default:
//
//   - https only; a URL with a user name or password, or any other scheme (http, file, data, ftp, ...), is refused.
//   - The connection goes only to a public address. The check is made on the address the socket is about to connect
//     to (libcurl's open-socket callback), for every connection of every redirect hop, so a name that resolves to a
//     private address -- at first, or only on a second lookup (DNS rebinding) -- never gets a connection. Refused:
//     loopback, unspecified, link-local (the cloud metadata address 169.254.169.254 among them), private (RFC 1918,
//     ULA), carrier-grade NAT, multicast, broadcast, reserved and documentation ranges, and an IPv6 address that
//     carries any of those IPv4 ones (mapped, NAT64, 6to4).
//   - Redirects are followed here, not by libcurl: at most five, each URL checked as the first was, and an https URL
//     that redirects to anything but https is refused.
//   - No cookies, no stored credentials (no .netrc, no Keychain), no proxy (the proxy environment variables are
//     ignored), a generic User-Agent; no compression is asked for.
//   - At most `maxBytes` of body, streamed and cut off past it; connect and total time limits.
//
// What the body is (an image the engine can decode, of a size it will decode) is the caller's question: this file only
// moves bytes. Nothing here writes a file.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

struct sockaddr;

namespace avgen::assets {

// Why an address may not be connected to ("loopback", "private", ...), or nullopt for a public one. IPv4 and IPv6.
[[nodiscard]] std::optional<std::string> blockedAddressReason(const sockaddr& address);
// The same for an address written as text ("10.0.0.1", "::1"); nullopt also when the text is not an IP address.
[[nodiscard]] std::optional<std::string> blockedAddressTextReason(const std::string& text);

// How a fetch may go. The default is the only policy AV Gen's own hosts use. A test that needs its local server
// injects another through api::SessionOptions (never a file, a flag or an environment variable), and a hygiene test
// checks that nothing under src/ ever sets one.
struct WebFetchPolicy {
    // Connections to loopback addresses (127.0.0.0/8, ::1) are let through. Every other blocked range stays blocked.
    bool allowLoopback = false;
    // A PEM file of extra certificate authorities to trust (a test server's own). Empty: the system's.
    std::string extraCaFile;
    // Names resolved to fixed addresses before any lookup ("host:port:address", libcurl's form): a test's way to make
    // a public-looking name land on a private address, the case DNS rebinding produces.
    std::vector<std::string> pinnedNames;
    std::size_t maxBytes = 25u * 1024u * 1024u;
    // reference.fetch_file's cap (a model, an animation or a .zip of them): the largest mocap packs and characters with
    // their textures embedded run to tens of megabytes. That tool fetches with maxBytes set to this.
    std::size_t maxFileBytes = 100u * 1024u * 1024u;
    // reference.fetch_texture_set's cap: a PBR texture set (one .zip from ambientCG, or a few images from Poly Haven)
    // at 4K runs to 60 to 150 MB; 8K PNG sets are larger than the engine can use. That tool fetches with maxBytes set to
    // what is left of this across the set's files.
    std::size_t maxTextureSetBytes = 200u * 1024u * 1024u;
    // When not empty, only these hosts (exact names, case-insensitive) are connected to, on every hop of every redirect;
    // any other host is refused before a connection. reference.fetch_texture_set sets its own list; a test's policy may
    // name its server.
    std::vector<std::string> allowedHosts;
    int maxRedirects = 5;
    std::chrono::seconds connectTimeout{10};
    std::chrono::seconds totalTimeout{60};
};

struct WebFetchResult {
    std::vector<std::uint8_t> body;
    std::string finalUrl;    // the URL the body came from, after redirects
    std::string contentType; // as the server said (never trusted for what the body is)
    std::vector<std::string> redirects; // each hop's URL after the first
};

struct WebFetchError {
    // "invalid-url", "scheme", "credentials", "address", "host", "redirect", "too-large", "timeout", "network", "http",
    // "cancelled", "unavailable"
    std::string kind;
    std::string message;
};

// Fetches `url` under `policy`. `cancelled` is polled while the transfer runs. Blocking: call it off the host thread.
[[nodiscard]] std::optional<WebFetchError> fetchWeb(const std::string& url, const WebFetchPolicy& policy,
                                                    const std::function<bool()>& cancelled, WebFetchResult& out);

// Checks a URL before any connection: https, a host, no user name or password, and a host written as an IP address
// only when that address is allowed. Returns the error, or nullopt when it may be tried.
[[nodiscard]] std::optional<WebFetchError> checkWebUrl(const std::string& url, const WebFetchPolicy& policy = {});

// The User-Agent every fetch sends: the product's generic name, nothing of the person, the machine or the project.
inline constexpr const char* kWebFetchUserAgent = "AVGen-ReferenceFetch/1";

} // namespace avgen::assets
