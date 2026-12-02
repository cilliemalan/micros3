// Tests for the web UI port: the request guards (UI6) and static serving (U11).

#include "micros3/store.h"
#include "micros3/ui_api.h"

#include "temp_dir.h"

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <iterator>
#include <optional>
#include <string>

namespace {

using micros3::http::Request;
using micros3::http::Response;
using micros3::ui::guard;
using micros3::ui::host_allowed;

using micros3::ui::Scheme;

constexpr Scheme kHttp = Scheme::http;
constexpr Scheme kHttps = Scheme::https;

Request make_request(std::string method, std::optional<std::string> host,
                     std::optional<std::string> origin = std::nullopt) {
    Request request;
    request.method = std::move(method);
    request.path = "/api/health";
    request.request_id = "TEST";
    if (host) request.headers.emplace_back("host", *host);
    if (origin) request.headers.emplace_back("origin", *origin);
    return request;
}

void expect_forbidden(const std::optional<Response> &response) {
    ASSERT_TRUE(response.has_value());
    EXPECT_EQ(response->status, 403);
    const auto body = nlohmann::json::parse(response->body);
    EXPECT_EQ(body["error"]["code"], "AccessForbidden");
    EXPECT_FALSE(body["error"]["message"].get<std::string>().empty());
}

TEST(UiGuard, LocalhostPasses) {
    EXPECT_TRUE(host_allowed("localhost"));
    EXPECT_TRUE(host_allowed("LocalHost"));
    EXPECT_TRUE(host_allowed("localhost:3924"));
    EXPECT_FALSE(guard(make_request("GET", "localhost:3924"), kHttp));
}

TEST(UiGuard, IpLiteralsPass) {
    EXPECT_TRUE(host_allowed("127.0.0.1"));
    EXPECT_TRUE(host_allowed("127.0.0.1:3924"));
    EXPECT_TRUE(host_allowed("192.168.1.20:3924"));
    EXPECT_TRUE(host_allowed("[::1]"));
    EXPECT_TRUE(host_allowed("[::1]:3924"));
    EXPECT_TRUE(host_allowed("[fe80::1:2]:3924"));
    EXPECT_FALSE(guard(make_request("GET", "10.0.0.5:3924"), kHttp));
    EXPECT_FALSE(guard(make_request("DELETE", "[::1]:3924"), kHttp));
}

TEST(UiGuard, RebindingNameIsRefused) {
    EXPECT_FALSE(host_allowed("attacker.example"));
    EXPECT_FALSE(host_allowed("attacker.example:3924"));
    EXPECT_FALSE(host_allowed("localhost.attacker.example:3924"));
    EXPECT_FALSE(host_allowed("localhost."));
    EXPECT_FALSE(host_allowed("127.0.0.1.nip.io:3924"));
    expect_forbidden(guard(make_request("GET", "attacker.example:3924"), kHttp));
}

TEST(UiGuard, ProxyRewrittenHostIsRefused) {
    expect_forbidden(guard(make_request("GET", "micros3-ui.internal"), kHttp));
}

TEST(UiGuard, MissingHostIsRefused) {
    EXPECT_FALSE(host_allowed(""));
    expect_forbidden(guard(make_request("GET", std::nullopt), kHttp));
}

// TLS7: the port is not checked, so the UI works behind a remapped port.
TEST(UiGuard, AnyPortPasses) {
    EXPECT_TRUE(host_allowed("localhost:3923"));
    EXPECT_TRUE(host_allowed("localhost:8080"));
    EXPECT_TRUE(host_allowed("127.0.0.1:80"));
    EXPECT_TRUE(host_allowed("[::1]:65535"));
    EXPECT_FALSE(guard(make_request("GET", "localhost:8080"), kHttp));
    EXPECT_FALSE(guard(make_request("POST", "localhost:8080", "http://localhost:8080"), kHttp));
}

TEST(UiGuard, MalformedPortIsRefused) {
    EXPECT_FALSE(host_allowed("localhost:"));
    EXPECT_FALSE(host_allowed("localhost:03924x"));
    EXPECT_FALSE(host_allowed("localhost:3924:3924"));
    EXPECT_FALSE(host_allowed("localhost:1003924"));
    EXPECT_FALSE(host_allowed("localhost:65536"));
    EXPECT_FALSE(host_allowed("[::1]:"));
    expect_forbidden(guard(make_request("GET", "localhost:"), kHttp));
}

TEST(UiGuard, DotLocalhostNamesPass) {
    EXPECT_TRUE(host_allowed("s3.dev.localhost"));
    EXPECT_TRUE(host_allowed("s3.dev.localhost:3924"));
    EXPECT_TRUE(host_allowed("MicroS3.LOCALHOST:443"));
    EXPECT_TRUE(host_allowed("my-app_1.localhost"));
    EXPECT_FALSE(guard(make_request("GET", "s3.dev.localhost:3924"), kHttp));
    EXPECT_FALSE(guard(make_request("PUT", "s3.dev.localhost", "http://s3.dev.localhost"), kHttp));
}

TEST(UiGuard, LookalikeNamesAreRefused) {
    EXPECT_FALSE(host_allowed("localhost.evil.com"));
    EXPECT_FALSE(host_allowed("evillocalhost"));
    EXPECT_FALSE(host_allowed("evillocalhost:3924"));
    EXPECT_FALSE(host_allowed(".localhost"));
    EXPECT_FALSE(host_allowed("a..localhost"));
    EXPECT_FALSE(host_allowed("a b.localhost"));
    EXPECT_FALSE(host_allowed("evil.com/.localhost"));
    EXPECT_FALSE(host_allowed("s3.localhost."));
    expect_forbidden(guard(make_request("GET", "localhost.evil.com"), kHttp));
    expect_forbidden(guard(make_request("GET", "evillocalhost"), kHttp));
}

TEST(UiGuard, MalformedHostIsRefused) {
    EXPECT_FALSE(host_allowed("[::1"));
    EXPECT_FALSE(host_allowed("[::1]x"));
    EXPECT_FALSE(host_allowed("[localhost]"));
    EXPECT_FALSE(host_allowed("[127.0.0.1]"));
    EXPECT_FALSE(host_allowed("::1"));
    EXPECT_FALSE(host_allowed("[fe80::1%25eth0]"));
    EXPECT_FALSE(host_allowed("256.0.0.1"));
    EXPECT_FALSE(host_allowed("user@localhost"));
}

TEST(UiGuard, PostWithForeignOriginIsRefused) {
    expect_forbidden(guard(make_request("POST", "localhost:3924", "http://attacker.example"), kHttp));
    expect_forbidden(guard(make_request("PUT", "localhost:3924", "http://attacker.example"), kHttp));
    expect_forbidden(guard(make_request("DELETE", "localhost:3924", "http://attacker.example"), kHttp));
    // Same host, but another scheme or port is another origin.
    expect_forbidden(guard(make_request("POST", "localhost:3924", "https://localhost:3924"), kHttp));
    expect_forbidden(guard(make_request("POST", "localhost:3924", "http://localhost:3923"), kHttp));
    expect_forbidden(guard(make_request("POST", "localhost:3924", "http://localhost.evil.com:3924"), kHttp));
    expect_forbidden(guard(make_request("POST", "localhost:3924", "http://localhost"), kHttp));
    // Sandboxed frames and some redirects send "null".
    expect_forbidden(guard(make_request("POST", "localhost:3924", "null"), kHttp));
}

TEST(UiGuard, PostWithOwnOriginPasses) {
    EXPECT_FALSE(guard(make_request("POST", "localhost:3924", "http://localhost:3924"), kHttp));
    EXPECT_FALSE(guard(make_request("PUT", "127.0.0.1:3924", "http://127.0.0.1:3924"), kHttp));
    EXPECT_FALSE(guard(make_request("DELETE", "localhost", "http://localhost"), kHttp));
}

// TLS7: Origin is compared against the listener's scheme.
TEST(UiGuard, HttpsOriginPassesOnlyOnTlsListener) {
    EXPECT_FALSE(guard(make_request("POST", "localhost:3924", "https://localhost:3924"), kHttps));
    EXPECT_FALSE(guard(make_request("DELETE", "s3.dev.localhost:8443", "https://s3.dev.localhost:8443"), kHttps));
    expect_forbidden(guard(make_request("POST", "localhost:3924", "https://localhost:3924"), kHttp));
    expect_forbidden(guard(make_request("POST", "localhost:3924", "http://localhost:3924"), kHttps));
    expect_forbidden(guard(make_request("POST", "localhost:3924", "https://attacker.example"), kHttps));
    EXPECT_FALSE(guard(make_request("POST", "localhost:3924"), kHttps));
    EXPECT_FALSE(guard(make_request("GET", "localhost:3924", "https://attacker.example"), kHttps));
}

TEST(UiGuard, PostWithNoOriginPasses) {
    EXPECT_FALSE(guard(make_request("POST", "localhost:3924"), kHttp));
    EXPECT_FALSE(guard(make_request("PUT", "127.0.0.1"), kHttp));
    EXPECT_FALSE(guard(make_request("DELETE", "[::1]:3924"), kHttp));
}

TEST(UiGuard, GetWithForeignOriginPasses) {
    EXPECT_FALSE(guard(make_request("GET", "localhost:3924", "http://attacker.example"), kHttp));
    EXPECT_FALSE(guard(make_request("HEAD", "localhost:3924", "http://attacker.example"), kHttp));
}

TEST(UiGuard, OtherChangingMethodsAreCheckedToo) {
    expect_forbidden(guard(make_request("PATCH", "localhost:3924", "http://attacker.example"), kHttp));
}

TEST(UiGuard, ForeignOriginDoesNotHelpABadHost) {
    expect_forbidden(guard(make_request("POST", "attacker.example", "http://attacker.example"), kHttp));
}

// The service runs the guards before routing, so even an unknown path is
// refused with 403, not 404.
TEST(UiService, GuardsRunBeforeRouting) {
    micros3::test::TempDir dir;
    micros3::Store store(dir.path());
    micros3::UiService service(store);

    auto refused = service.begin(make_request("GET", "attacker.example:3924"));
    EXPECT_EQ(refused->on_end().status, 403);

    Request unknown = make_request("GET", "attacker.example:3924");
    unknown.path = "/no/such/path";
    EXPECT_EQ(service.begin(unknown)->on_end().status, 403);

    auto passed = service.begin(make_request("GET", "localhost:3924"));
    EXPECT_EQ(passed->on_end().status, 200);
    EXPECT_EQ(service.begin(make_request("GET", "localhost:4000"))->on_end().status, 200);
}

// The value of the response header `name` (any case), or "".
std::string header(const Response &response, std::string_view name) {
    for (const auto &[key, value] : response.headers) {
        if (key.size() == name.size() &&
            std::equal(key.begin(), key.end(), name.begin(), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            })) {
            return value;
        }
    }
    return "";
}

// A small asset table standing in for the embedded UI build.
const unsigned char kIndex[] = {'<', 'h', '1', '>', 'h', 'i', '<', '/', 'h', '1', '>'};
const unsigned char kScript[] = {'1', ';'};
const unsigned char kStyle[] = {'a', '{', '}'};
const micros3::ui::Asset kTestAssets[] = {
    {"/assets/index-abc.css", "text/css; charset=utf-8", kStyle, sizeof(kStyle)},
    {"/assets/index-abc.js", "text/javascript; charset=utf-8", kScript, sizeof(kScript)},
    {"/favicon.ico", "image/x-icon", nullptr, 0},
    {"/index.html", "text/html; charset=utf-8", kIndex, sizeof(kIndex)},
};

class UiStatic : public ::testing::Test {
protected:
    Response get(std::string method, std::string path, std::string query = "") {
        Request request = make_request(std::move(method), "localhost:3924");
        request.path = std::move(path);
        request.query = std::move(query);
        return service.begin(request)->on_end();
    }

    void expect_not_found(const Response &response) {
        EXPECT_EQ(response.status, 404);
        const auto body = nlohmann::json::parse(response.body);
        EXPECT_EQ(body["error"]["code"], "NotFound");
        EXPECT_NE(header(response, "content-type").find("application/json"), std::string::npos);
    }

    micros3::test::TempDir dir;
    micros3::Store store{dir.path()};
    micros3::UiService service{store, kHttp, micros3::ui::Assets{kTestAssets, std::size(kTestAssets)}};
};

TEST_F(UiStatic, RootServesIndexHtml) {
    const Response response = get("GET", "/");
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, "<h1>hi</h1>");
    EXPECT_EQ(header(response, "content-type"), "text/html; charset=utf-8");
    EXPECT_EQ(header(response, "cache-control"), "no-cache");
    EXPECT_EQ(header(response, "x-content-type-options"), "nosniff");
    EXPECT_EQ(header(response, "referrer-policy"), "no-referrer");
    EXPECT_NE(header(response, "content-security-policy").find("default-src 'self'"), std::string::npos);

    // index.html is also served at its own name, and a query does not matter.
    EXPECT_EQ(get("GET", "/index.html").body, "<h1>hi</h1>");
    EXPECT_EQ(get("GET", "/", "x=1").body, "<h1>hi</h1>");
}

TEST_F(UiStatic, AssetsHaveTheirContentTypes) {
    const Response script = get("GET", "/assets/index-abc.js");
    EXPECT_EQ(script.status, 200);
    EXPECT_EQ(script.body, "1;");
    EXPECT_EQ(header(script, "content-type"), "text/javascript; charset=utf-8");
    EXPECT_EQ(header(script, "cache-control"), "public, max-age=31536000, immutable");

    const Response style = get("GET", "/assets/index-abc.css");
    EXPECT_EQ(style.body, "a{}");
    EXPECT_EQ(header(style, "content-type"), "text/css; charset=utf-8");

    const Response icon = get("GET", "/favicon.ico");
    EXPECT_EQ(icon.status, 200);
    EXPECT_EQ(icon.body, "");
    EXPECT_EQ(header(icon, "cache-control"), "no-cache");
}

TEST_F(UiStatic, HeadHasNoBody) {
    const Response response = get("HEAD", "/");
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, "");
    ASSERT_TRUE(response.reported_length.has_value());
    EXPECT_EQ(*response.reported_length, sizeof(kIndex));
    EXPECT_EQ(header(response, "content-type"), "text/html; charset=utf-8");
    EXPECT_EQ(get("HEAD", "/assets/index-abc.js").reported_length, 2u);
}

TEST_F(UiStatic, UnknownPathsAreNotFound) {
    expect_not_found(get("GET", "/nope"));
    expect_not_found(get("GET", "/assets/"));
    expect_not_found(get("GET", "/assets/missing.js"));
    expect_not_found(get("GET", "/assets"));
    expect_not_found(get("GET", "//index.html"));
    expect_not_found(get("GET", "/index.html/"));
    expect_not_found(get("GET", "/assets/../index.html"));
    expect_not_found(get("GET", "/api"));
}

TEST_F(UiStatic, S3RequestsAreNotFound) {
    expect_not_found(get("GET", "/photos", "list-type=2"));
    expect_not_found(get("GET", "/photos/2026/a.jpg"));
    expect_not_found(get("PUT", "/photos"));
    expect_not_found(get("PUT", "/photos/a.jpg"));
    expect_not_found(get("DELETE", "/photos/a.jpg"));
    expect_not_found(get("POST", "/photos", "delete"));
    expect_not_found(get("HEAD", "/photos"));
}

TEST_F(UiStatic, OnlyGetAndHeadOnFiles) {
    for (const char *method : {"POST", "PUT", "DELETE", "PATCH", "OPTIONS"}) {
        for (const char *path : {"/", "/index.html", "/assets/index-abc.js"}) {
            const Response response = get(method, path);
            EXPECT_EQ(response.status, 405) << method << " " << path;
            EXPECT_EQ(nlohmann::json::parse(response.body)["error"]["code"], "MethodNotAllowed");
        }
    }
}

TEST_F(UiStatic, GuardsRunBeforeStaticFiles) {
    Request request = make_request("GET", "attacker.example:3924");
    request.path = "/";
    EXPECT_EQ(service.begin(request)->on_end().status, 403);
}

void expect_security_headers(const Response &response) {
    EXPECT_EQ(header(response, "content-security-policy"),
              "default-src 'self'; img-src 'self' blob: data:; connect-src 'self'; style-src 'self'; "
              "object-src 'none'; frame-ancestors 'none'")
        << response.status;
    EXPECT_EQ(header(response, "x-content-type-options"), "nosniff") << response.status;
    EXPECT_EQ(header(response, "referrer-policy"), "no-referrer") << response.status;
    EXPECT_EQ(header(response, "strict-transport-security"), "") << response.status;
}

// Every response from the UI service carries the headers (U21), not just the
// pages: API replies, errors, object content and refusals too.
TEST_F(UiStatic, EveryResponseCarriesTheSecurityHeaders) {
    expect_security_headers(get("GET", "/"));
    expect_security_headers(get("HEAD", "/assets/index-abc.js"));
    expect_security_headers(get("GET", "/no/such/file"));
    expect_security_headers(get("POST", "/index.html"));
    expect_security_headers(get("GET", "/api/health"));
    expect_security_headers(get("GET", "/api/buckets"));
    expect_security_headers(get("GET", "/api/buckets/missing/objects"));
    expect_security_headers(get("GET", "/api/nothing"));

    Request create = make_request("POST", "localhost:3924");
    create.path = "/api/buckets";
    auto exchange = service.begin(create);
    exchange->on_data(R"({"name":"safe-bucket"})");
    const Response created = exchange->on_end();
    EXPECT_EQ(created.status, 200);
    expect_security_headers(created);

    Request upload = make_request("PUT", "localhost:3924");
    upload.path = "/api/buckets/safe-bucket/object";
    upload.query = "key=page.html";
    upload.headers.emplace_back("content-type", "text/html");
    upload.headers.emplace_back("content-length", "22");
    auto put = service.begin(upload);
    put->on_data("<script>1</script>!!!!");
    const Response stored = put->on_end();
    EXPECT_EQ(stored.status, 200);
    expect_security_headers(stored);

    const Response content = get("GET", "/api/buckets/safe-bucket/object", "key=page.html");
    EXPECT_EQ(content.status, 200);
    expect_security_headers(content);

    Request refused = make_request("POST", "localhost:3924", "http://attacker.example");
    refused.path = "/api/buckets";
    const Response forbidden = service.begin(refused)->on_end();
    EXPECT_EQ(forbidden.status, 403);
    expect_security_headers(forbidden);
}

} // namespace
