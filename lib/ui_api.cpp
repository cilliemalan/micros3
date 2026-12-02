#include "micros3/ui_api.h"

#include "micros3/buckets.h"
#include "micros3/clock.h"
#include "micros3/cors.h"
#include "micros3/digest.h"
#include "micros3/handlers.h"
#include "micros3/listing.h"
#include "micros3/objects.h"
#include "micros3/store.h"
#include "micros3/uploads.h"
#include "micros3/url.h"

#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <functional>
#include <set>
#include <system_error>
#include <variant>
#include <vector>

namespace micros3 {

namespace ui {

http::Response json_response(int status, const std::string &body) {
    http::Response response;
    response.status = status;
    response.set_header("Content-Type", "application/json; charset=utf-8");
    response.set_header("Cache-Control", "no-store");
    response.body = body;
    return response;
}

http::Response json_error(int status, const std::string &code, const std::string &message) {
    const nlohmann::json body = {{"error", {{"code", code}, {"message", message}}}};
    return json_response(status, body.dump());
}

namespace {

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// True when `text` is one to five decimal digits naming a port number.
bool valid_port(std::string_view text) {
    if (text.empty() || text.size() > 5) return false;
    unsigned value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<unsigned>(c - '0');
    }
    return value <= 65535;
}

// True when `name` is `localhost` or ends in `.localhost` (any case), with
// each label before it made of letters, digits, `-` and `_`.
bool is_localhost_name(std::string_view name) {
    constexpr std::string_view kLocalhost = "localhost";
    if (name.size() < kLocalhost.size() || !iequals(name.substr(name.size() - kLocalhost.size()), kLocalhost)) {
        return false;
    }
    if (name.size() == kLocalhost.size()) return true;
    std::string_view labels = name.substr(0, name.size() - kLocalhost.size());
    if (labels.back() != '.') return false;
    labels.remove_suffix(1);
    std::size_t label = 0;
    for (char c : labels) {
        if (c == '.') {
            if (label == 0) return false;
            label = 0;
        } else if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') {
            ++label;
        } else {
            return false;
        }
    }
    return label != 0;
}

bool is_address(int family, std::string_view text) {
    if (text.empty() || text.size() > 45) return false;
    const std::string copy(text);
    unsigned char buffer[16];
    return ::inet_pton(family, copy.c_str(), buffer) == 1;
}

http::Response forbidden(const std::string &message) { return json_error(403, "AccessForbidden", message); }

} // namespace

bool host_allowed(std::string_view host) {
    std::string_view name = host;
    std::string_view port_text;
    bool has_port = false;
    if (!host.empty() && host.front() == '[') {
        const std::size_t close = host.find(']');
        if (close == std::string_view::npos) return false;
        name = host.substr(1, close - 1);
        const std::string_view rest = host.substr(close + 1);
        if (!rest.empty()) {
            if (rest.front() != ':') return false;
            has_port = true;
            port_text = rest.substr(1);
        }
        if (!is_address(AF_INET6, name)) return false;
    } else {
        const std::size_t colon = host.find(':');
        if (colon != std::string_view::npos) {
            name = host.substr(0, colon);
            port_text = host.substr(colon + 1);
            has_port = true;
        }
        if (!is_localhost_name(name) && !is_address(AF_INET, name)) return false;
    }
    return !has_port || valid_port(port_text);
}

std::optional<http::Response> guard(const http::Request &request, Scheme scheme) {
    const auto host = request.header("host");
    if (!host) return forbidden("The request has no Host header.");
    if (!host_allowed(*host)) {
        return forbidden("The Host header must name localhost, a name ending in .localhost, or an IP address.");
    }
    if (request.method != "GET" && request.method != "HEAD") {
        if (const auto origin = request.header("origin")) {
            const char *prefix = scheme == Scheme::https ? "https://" : "http://";
            if (*origin != prefix + std::string(*host)) {
                return forbidden("Requests from another origin may not change anything.");
            }
        }
    }
    return std::nullopt;
}

void add_security_headers(http::Response &response) {
    response.set_header("Content-Security-Policy",
                        "default-src 'self'; img-src 'self' blob: data:; connect-src 'self'; style-src 'self'; "
                        "object-src 'none'; frame-ancestors 'none'");
    response.set_header("X-Content-Type-Options", "nosniff");
    response.set_header("Referrer-Policy", "no-referrer");
}

http::Response serve_static(const Assets &assets, const http::Request &request) {
    const std::string_view path = request.path == "/" ? std::string_view("/index.html") : request.path;
    const Asset *asset = assets.find(path);
    if (!asset) return json_error(404, "NotFound", "Not found.");
    if (request.method != "GET" && request.method != "HEAD") {
        return json_error(405, "MethodNotAllowed", "The specified method is not allowed against this resource.");
    }
    http::Response response;
    response.set_header("Content-Type", std::string(asset->content_type));
    // Vite names the files under /assets/ by a hash of their content, so a
    // changed file has a new name. Everything else, index.html above all, must
    // be checked each time so a new build is picked up.
    constexpr std::string_view kHashed = "/assets/";
    if (path.substr(0, kHashed.size()) == kHashed) {
        response.set_header("Cache-Control", "public, max-age=31536000, immutable");
    } else {
        response.set_header("Cache-Control", "no-cache");
    }
    if (request.method == "HEAD") {
        response.reported_length = asset->size;
    } else {
        response.body = std::string(asset->bytes());
    }
    return response;
}

const Asset *Assets::find(std::string_view path) const {
    for (const Asset &asset : *this) {
        if (asset.path == path) return &asset;
    }
    return nullptr;
}

} // namespace ui

namespace {

using ExchangePtr = std::unique_ptr<http::Exchange>;

// The most bytes a JSON or CORS XML request body may hold.
constexpr std::size_t kMaxJsonBody = 1024 * 1024;

ExchangePtr fixed(http::Response response) { return std::make_unique<http::FixedExchange>(std::move(response)); }

http::Response error(const S3Error &e) { return ui::json_error(e.status, e.code, e.message); }

http::Response no_content() {
    http::Response response;
    response.status = 204;
    response.set_header("Cache-Control", "no-store");
    return response;
}

http::Response method_not_allowed() {
    return ui::json_error(405, "MethodNotAllowed", "The specified method is not allowed against this resource.");
}

S3Error invalid_bucket_name() { return {400, "InvalidBucketName", "The specified bucket is not valid."}; }

S3Error no_such_cors() { return {404, "NoSuchCORSConfiguration", "The CORS configuration does not exist"}; }

S3Error malformed_json(std::string message = "The request body is not a valid JSON object.") {
    return {400, "MalformedJSON", std::move(message)};
}

// Collects a small body, then answers with `handler(body)`. A body over
// kMaxJsonBody is answered with MaxMessageLengthExceeded, in JSON.
class JsonBodyExchange : public http::Exchange {
public:
    using Handler = std::function<http::Response(std::string body)>;
    explicit JsonBodyExchange(Handler handler) : handler_(std::move(handler)) {}
    void on_data(std::string_view chunk) override {
        if (too_long_) return;
        if (chunk.size() > kMaxJsonBody - body_.size()) {
            too_long_ = true;
            body_.clear();
            return;
        }
        body_.append(chunk);
    }
    http::Response on_end() override {
        if (too_long_) return error(max_message_length_exceeded());
        return handler_(std::move(body_));
    }

private:
    Handler handler_;
    std::string body_;
    bool too_long_ = false;
};

// A changing request that takes no body runs once the body has ended, as S3
// requests do, so a request cut short changes nothing.
ExchangePtr after_body(std::function<http::Response()> action) {
    return std::make_unique<JsonBodyExchange>([action = std::move(action)](std::string) { return action(); });
}

nlohmann::json bucket_json(const buckets::Bucket &bucket) {
    return {{"name", bucket.name}, {"region", bucket.region}, {"created", clock::iso8601(bucket.created_ms)}};
}

http::Response list_buckets(Store &store) {
    nlohmann::json list = nlohmann::json::array();
    for (const buckets::Bucket &bucket : buckets::list(store, "", "", std::nullopt, SIZE_MAX)) {
        list.push_back(bucket_json(bucket));
    }
    return ui::json_response(200, nlohmann::json{{"buckets", std::move(list)}}.dump());
}

http::Response create_bucket(Store &store, const std::string &body) {
    const nlohmann::json parsed = nlohmann::json::parse(body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return error(malformed_json());
    const auto name = parsed.find("name");
    if (name == parsed.end() || !name->is_string()) {
        return error(malformed_json("The request body must have a string \"name\"."));
    }
    std::string region(buckets::kDefaultRegion);
    if (const auto given = parsed.find("region"); given != parsed.end() && !given->is_null()) {
        if (!given->is_string()) return error(malformed_json("The \"region\" must be a string."));
        if (!given->get_ref<const std::string &>().empty()) region = given->get<std::string>();
    }
    const std::string bucket_name = name->get<std::string>();
    if (!buckets::valid_name(bucket_name)) return error(invalid_bucket_name());
    if (!buckets::valid_region(region)) {
        return error({400, "InvalidLocationConstraint", "The specified location-constraint is not valid."});
    }
    if (buckets::create(store, bucket_name, region, clock::now_ms())) {
        return error({409, "BucketAlreadyOwnedByYou",
                      "Your previous request to create the named bucket succeeded and you already own it."});
    }
    const auto created = buckets::find(store, bucket_name);
    if (!created) return error(internal_error());
    return ui::json_response(200, bucket_json(*created).dump());
}

http::Response get_bucket(Store &store, const std::string &name) {
    const auto bucket = buckets::find(store, name);
    if (!bucket) return error(no_such_bucket());
    nlohmann::json body = bucket_json(*bucket);
    // Every bucket has the SSE-S3 default, which cannot be changed.
    body["encryption"] = "AES256";
    body["cors"] = cors::load(store, name).config.has_value();
    return ui::json_response(200, body.dump());
}

http::Response delete_bucket(Store &store, const std::string &name) {
    switch (buckets::remove(store, name)) {
    case buckets::DeleteResult::NoSuchBucket: return error(no_such_bucket());
    case buckets::DeleteResult::NotEmpty:
        return error({409, "BucketNotEmpty", "The bucket you tried to delete is not empty"});
    case buckets::DeleteResult::Deleted: break;
    }
    return no_content();
}

http::Response empty_bucket(Store &store, const std::string &name) {
    if (buckets::empty(store, name) == buckets::EmptyResult::NoSuchBucket) return error(no_such_bucket());
    return no_content();
}

http::Response get_cors(Store &store, const std::string &name) {
    const cors::Lookup lookup = cors::load(store, name);
    if (!lookup.bucket_exists) return error(no_such_bucket());
    if (!lookup.config) return error(no_such_cors());
    http::Response response;
    response.set_header("Content-Type", "application/xml");
    response.set_header("Cache-Control", "no-store");
    response.body = cors::to_xml(*lookup.config);
    return response;
}

http::Response put_cors(Store &store, const std::string &name, const std::string &body) {
    if (!cors::load(store, name).bucket_exists) return error(no_such_bucket());
    auto parsed = cors::parse(body);
    if (auto *e = std::get_if<S3Error>(&parsed)) return error(*e);
    if (!cors::save(store, name, std::get<cors::Configuration>(parsed))) return error(no_such_bucket());
    return no_content();
}

http::Response delete_cors(Store &store, const std::string &name) {
    if (!cors::save(store, name, std::nullopt)) return error(no_such_bucket());
    return no_content();
}

// Serializes a reply. Keys and header values may hold bytes that are not
// UTF-8; those are replaced rather than failing.
std::string dump(const nlohmann::json &json) {
    return json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

S3Error key_too_long() { return {400, "KeyTooLongError", "Your key is too long"}; }

S3Error missing_key() { return invalid_argument("The request must name an object in a non-empty \"key\" query parameter."); }

// The `key` query parameter, checked: present, not empty, and not too long.
std::variant<std::string, S3Error> key_param(const url::Query &query) {
    auto key = query.get("key");
    if (!key || key->empty()) return missing_key();
    if (key->size() > objects::kMaxKeyBytes) return key_too_long();
    return std::move(*key);
}

nlohmann::json summary_json(const objects::Object &object) {
    return {{"key", object.key},
            {"size", object.size},
            {"etag", object.etag},
            {"lastModified", clock::iso8601(object.last_modified_ms)}};
}

nlohmann::json meta_json(const objects::Object &object) {
    nlohmann::json body = summary_json(object);
    nlohmann::json headers = nlohmann::json::object();
    for (const auto &[name, value] : object.headers) headers[name] = value;
    body["headers"] = std::move(headers);
    return body;
}

http::Response list_objects(Store &store, const std::string &bucket, const url::Query &query) {
    listing::Request request;
    request.prefix = query.get("prefix").value_or("");
    request.delimiter = query.get("delimiter").value_or("");
    request.after = query.get("after").value_or("");
    if (const auto limit = query.get("limit"); limit && !limit->empty()) {
        std::size_t value = 0;
        for (char c : *limit) {
            if (c < '0' || c > '9' || value > listing::kMaxKeys) {
                return error(invalid_argument("The \"limit\" must be a whole number from 1 to 1000."));
            }
            value = value * 10 + static_cast<std::size_t>(c - '0');
        }
        if (value < 1 || value > listing::kMaxKeys) {
            return error(invalid_argument("The \"limit\" must be a whole number from 1 to 1000."));
        }
        request.max_keys = value;
    }
    const auto page = listing::list(store, bucket, request);
    if (!page) return error(no_such_bucket());
    nlohmann::json folders = nlohmann::json::array();
    nlohmann::json objects = nlohmann::json::array();
    for (const listing::Entry &entry : page->entries) {
        if (entry.is_prefix) {
            folders.push_back(entry.key);
        } else {
            objects.push_back({{"key", entry.key},
                               {"size", entry.size},
                               {"etag", entry.etag},
                               {"lastModified", clock::iso8601(entry.last_modified_ms)}});
        }
    }
    nlohmann::json body = {{"folders", std::move(folders)}, {"objects", std::move(objects)}};
    if (page->truncated && !page->entries.empty()) body["next"] = page->entries.back().key;
    return ui::json_response(200, dump(body));
}

http::Response get_meta(Store &store, const std::string &bucket, const std::string &key) {
    const auto object = objects::find(store, bucket, key);
    if (!object) {
        if (!buckets::find(store, bucket)) return error(no_such_bucket());
        return error(no_such_key());
    }
    return ui::json_response(200, dump(meta_json(*object)));
}

bool token_char(unsigned char c) {
    if (c >= '0' && c <= '9') return true;
    if ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') return true;
    return std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
}

// A header value may hold tabs and any byte from 0x20 up, except DEL. CR,
// LF and other control bytes would break the response that sends it back.
bool valid_header_value(std::string_view value) {
    for (unsigned char c : value) {
        if (c == '\t') continue;
        if (c < 0x20 || c == 0x7f) return false;
    }
    return true;
}

// The stored headers named by a {headers: {...}} body, with their stored
// names, or the error for a header the UI may not set.
std::variant<http::Headers, S3Error> headers_from_body(const nlohmann::json &given) {
    http::Request carrier;
    std::set<std::string> seen;
    for (const auto &[name, value] : given.items()) {
        if (!value.is_string()) return malformed_json("Every header value must be a string.");
        std::string lower;
        for (char c : name) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        if (lower.empty()) return invalid_argument("A header name is empty.");
        for (unsigned char c : lower) {
            if (!token_char(c)) return invalid_argument("The header name \"" + name + "\" is not valid.");
        }
        if (!seen.insert(lower).second) return invalid_argument("The header \"" + name + "\" is given twice.");
        const std::string &text = value.get_ref<const std::string &>();
        if (!valid_header_value(text)) {
            return invalid_argument("The value of the header \"" + name + "\" holds a control character.");
        }
        carrier.headers.emplace_back(lower, text);
    }
    http::Headers headers = objects::metadata_from(carrier);
    if (headers.size() != carrier.headers.size()) {
        return invalid_argument("Only Content-Type, Cache-Control, Content-Disposition, Content-Encoding, "
                                "Content-Language, Expires and x-amz-meta-* headers can be stored.");
    }
    if (objects::user_metadata_bytes(headers) > objects::kMaxUserMetadataBytes) {
        return S3Error{400, "MetadataTooLarge", "Your metadata headers exceed the maximum allowed metadata size."};
    }
    return headers;
}

http::Response put_meta(Store &store, const std::string &bucket, const std::string &key, const std::string &body) {
    const nlohmann::json parsed = nlohmann::json::parse(body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return error(malformed_json());
    const auto given = parsed.find("headers");
    if (given == parsed.end() || !given->is_object()) {
        return error(malformed_json("The request body must have an object \"headers\"."));
    }
    auto headers = headers_from_body(*given);
    if (auto *e = std::get_if<S3Error>(&headers)) return error(*e);
    switch (objects::update_headers(store, bucket, key, std::get<http::Headers>(headers))) {
    case objects::UpdateResult::NoSuchBucket: return error(no_such_bucket());
    case objects::UpdateResult::NoSuchKey: return error(no_such_key());
    case objects::UpdateResult::Updated: break;
    }
    return get_meta(store, bucket, key);
}

http::Response delete_objects(Store &store, const std::string &bucket, const std::string &body) {
    const nlohmann::json parsed = nlohmann::json::parse(body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return error(malformed_json());
    const auto given = parsed.find("keys");
    if (given == parsed.end() || !given->is_array()) {
        return error(malformed_json("The request body must have an array \"keys\"."));
    }
    if (given->size() > listing::kMaxKeys) {
        return error(malformed_json("A batch takes at most 1000 keys."));
    }
    std::vector<std::string> keys;
    nlohmann::json errors = nlohmann::json::array();
    for (const nlohmann::json &key : *given) {
        if (!key.is_string()) return error(malformed_json("Every key must be a string."));
        const std::string &text = key.get_ref<const std::string &>();
        if (text.empty()) {
            errors.push_back({{"key", text}, {"code", "InvalidArgument"}, {"message", "The key is empty."}});
        } else if (text.size() > objects::kMaxKeyBytes) {
            const S3Error e = key_too_long();
            errors.push_back({{"key", text}, {"code", e.code}, {"message", e.message}});
        } else {
            keys.push_back(text);
        }
    }
    if (objects::remove_many(store, bucket, keys) == objects::DeleteResult::NoSuchBucket) {
        return error(no_such_bucket());
    }
    nlohmann::json deleted = nlohmann::json::array();
    for (const std::string &key : keys) deleted.push_back(key);
    return ui::json_response(200, dump({{"deleted", std::move(deleted)}, {"errors", std::move(errors)}}));
}

// One end of a copy, {bucket?, key}. The bucket defaults to the one in the path.
std::variant<std::pair<std::string, std::string>, S3Error> copy_end(const nlohmann::json &parsed, const char *name,
                                                                    const std::string &bucket) {
    const auto end = parsed.find(name);
    if (end == parsed.end() || !end->is_object()) {
        return malformed_json(std::string("The request body must have an object \"") + name + "\".");
    }
    std::string end_bucket = bucket;
    if (const auto b = end->find("bucket"); b != end->end() && !b->is_null()) {
        if (!b->is_string()) return malformed_json(std::string("The \"") + name + ".bucket\" must be a string.");
        if (!b->get_ref<const std::string &>().empty()) end_bucket = b->get<std::string>();
    }
    const auto k = end->find("key");
    if (k == end->end() || !k->is_string()) {
        return malformed_json(std::string("The \"") + name + "\" must have a string \"key\".");
    }
    std::string key = k->get<std::string>();
    if (key.empty()) return invalid_argument(std::string("The \"") + name + ".key\" is empty.");
    if (key.size() > objects::kMaxKeyBytes) return key_too_long();
    return std::make_pair(std::move(end_bucket), std::move(key));
}

http::Response copy_object(Store &store, const std::string &bucket, const std::string &body) {
    const nlohmann::json parsed = nlohmann::json::parse(body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return error(malformed_json());
    auto source = copy_end(parsed, "source", bucket);
    if (auto *e = std::get_if<S3Error>(&source)) return error(*e);
    auto destination = copy_end(parsed, "destination", bucket);
    if (auto *e = std::get_if<S3Error>(&destination)) return error(*e);
    bool move = false;
    if (const auto m = parsed.find("move"); m != parsed.end() && !m->is_null()) {
        if (!m->is_boolean()) return error(malformed_json("The \"move\" must be a boolean."));
        move = m->get<bool>();
    }
    const auto &[source_bucket, source_key] = std::get<0>(source);
    const auto &[destination_bucket, destination_key] = std::get<0>(destination);

    if (!buckets::find(store, source_bucket)) return error(no_such_bucket());
    if (!buckets::find(store, destination_bucket)) return error(no_such_bucket());
    const auto object = objects::find(store, source_bucket, source_key);
    if (!object) return error(no_such_key());
    if (source_bucket == destination_bucket && source_key == destination_key) {
        return error({400, "InvalidRequest", "An object cannot be copied or moved onto itself."});
    }

    objects::Object copied;
    try {
        if (objects::copy(store, *object, destination_bucket, destination_key, std::nullopt, copied) ==
            objects::CopyResult::NoSuchBucket) {
            return error(no_such_bucket());
        }
    } catch (const std::system_error &) {
        return error(internal_error());
    }
    nlohmann::json reply = summary_json(copied);
    if (move && objects::remove(store, source_bucket, source_key) == objects::DeleteResult::NoSuchBucket) {
        // The copy succeeded, but the source's bucket went away before the
        // delete. The copy stays; the caller is told the move is incomplete.
        return error({409, "MoveIncomplete", "The object was copied, but the source could not be deleted."});
    }
    return ui::json_response(200, dump(reply));
}

// The headers a UI upload stores: Content-Type, Cache-Control and
// x-amz-meta-*. Other metadata headers are set afterwards through `meta`.
http::Headers upload_metadata(const http::Request &request) {
    http::Headers stored;
    for (auto &[name, value] : objects::metadata_from(request)) {
        if (name == "Content-Type" || name == "Cache-Control" || name.rfind("x-amz-meta-", 0) == 0) {
            stored.emplace_back(std::move(name), std::move(value));
        }
    }
    return stored;
}

// Streams an upload body into staging/, then stores it as the object. The
// object row is written only once the whole body has arrived, so a body cut
// short or too large leaves no visible object.
class UploadExchange : public handlers::StagedBodyExchange {
public:
    UploadExchange(Store &store, const http::Request &request, std::string bucket, std::string key,
                   http::Headers metadata)
        : StagedBodyExchange(store, request, handlers::ExpectedDigests{}), bucket_(std::move(bucket)),
          key_(std::move(key)), metadata_(std::move(metadata)) {}

protected:
    http::Response error(const S3Error &e) const override { return ui::json_error(e.status, e.code, e.message); }

    http::Response commit(objects::StagedBlob &blob, const digest::Md5Digest &md5) override {
        objects::Object object;
        object.bucket = bucket_;
        object.key = key_;
        object.size = blob.size();
        object.etag = "\"" + digest::hex(md5) + "\"";
        object.last_modified_ms = clock::now_ms();
        object.headers = std::move(metadata_);
        try {
            object.blob_id = blob.commit();
        } catch (const std::system_error &) {
            return error(internal_error());
        }
        std::optional<std::string> replaced;
        objects::PutResult result;
        try {
            result = objects::put(store_, object, replaced);
        } catch (...) {
            objects::remove_blob(store_, object.blob_id);
            throw;
        }
        if (result == objects::PutResult::NoSuchBucket) {
            // The bucket was deleted while the body was uploading.
            objects::remove_blob(store_, object.blob_id);
            return error(no_such_bucket());
        }
        if (replaced) objects::remove_blob(store_, *replaced);
        return ui::json_response(200, dump(summary_json(object)));
    }

private:
    std::string bucket_;
    std::string key_;
    http::Headers metadata_;
};

ExchangePtr put_object(Store &store, const http::Request &request, const std::string &bucket, std::string key) {
    http::Headers metadata = upload_metadata(request);
    for (const auto &[name, value] : metadata) {
        if (!valid_header_value(value)) {
            return fixed(error(invalid_argument("The value of the header \"" + name + "\" holds a control character.")));
        }
    }
    if (objects::user_metadata_bytes(metadata) > objects::kMaxUserMetadataBytes) {
        return fixed(
            error({400, "MetadataTooLarge", "Your metadata headers exceed the maximum allowed metadata size."}));
    }
    if (auto e = handlers::check_content_length(store, request)) return fixed(error(*e));
    if (!buckets::find(store, bucket)) return fixed(error(no_such_bucket()));
    return std::make_unique<UploadExchange>(store, request, bucket, std::move(key), std::move(metadata));
}

// The file name part of a key: what follows the last `/`, or the whole key
// when that is empty.
std::string file_name(const std::string &key) {
    std::string name = key;
    while (!name.empty() && name.back() == '/') name.pop_back();
    if (const std::size_t slash = name.rfind('/'); slash != std::string::npos) name.erase(0, slash + 1);
    return name.empty() ? "download" : name;
}

// `attachment` with the file name as RFC 6266 and RFC 5987 say: a plain ASCII
// `filename` for old clients, and the exact name as UTF-8 in `filename*`.
std::string attachment(const std::string &key) {
    const std::string name = file_name(key);
    std::string ascii;
    std::string encoded;
    static constexpr char kHex[] = "0123456789ABCDEF";
    for (unsigned char c : name) {
        ascii.push_back(c >= 0x20 && c < 0x7f && c != '"' && c != '\\' ? static_cast<char>(c) : '_');
        const bool attr_char = (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z') ||
                               std::string_view("!#$&+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
        if (attr_char) {
            encoded.push_back(static_cast<char>(c));
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[c >> 4]);
            encoded.push_back(kHex[c & 0xf]);
        }
    }
    return "attachment; filename=\"" + ascii + "\"; filename*=UTF-8''" + encoded;
}

http::Response get_object(Store &store, const std::string &bucket, const std::string &key, bool with_body) {
    const auto object = objects::find(store, bucket, key);
    if (!object) {
        if (!buckets::find(store, bucket)) return error(no_such_bucket());
        return error(no_such_key());
    }
    http::Response response;
    std::string type = "binary/octet-stream";
    for (const auto &[name, value] : object->headers) {
        if (name == "Content-Type") type = value;
    }
    response.set_header("Content-Type", type);
    // Never rendered on the UI origin, whatever its type.
    response.set_header("Content-Disposition", attachment(object->key));
    response.set_header("X-Content-Type-Options", "nosniff");
    response.set_header("Cache-Control", "no-store");
    response.set_header("ETag", object->etag);
    response.set_header("Last-Modified", clock::http_date(object->last_modified_ms));
    if (!with_body) {
        response.reported_length = object->size;
        return response;
    }
    const std::filesystem::path path = store.blob_path(object->blob_id);
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return error(internal_error());
    response.file = std::make_shared<http::FileBody>(fd, 0, object->size);
    return response;
}

S3Error no_such_upload() {
    return {404, "NoSuchUpload",
            "The specified upload does not exist. The upload ID may be invalid, or the upload may have been "
            "aborted or completed."};
}

http::Response list_uploads(Store &store, const std::string &bucket, const url::Query &query) {
    uploads::ListRequest request;
    request.prefix = query.get("prefix").value_or("");
    request.key_marker = query.get("keyMarker").value_or("");
    request.upload_id_marker = query.get("uploadIdMarker").value_or("");
    if (const auto limit = query.get("limit"); limit && !limit->empty()) {
        std::size_t value = 0;
        for (char c : *limit) {
            if (c < '0' || c > '9' || value > uploads::kMaxListing) {
                return error(invalid_argument("The \"limit\" must be a whole number from 1 to 1000."));
            }
            value = value * 10 + static_cast<std::size_t>(c - '0');
        }
        if (value < 1 || value > uploads::kMaxListing) {
            return error(invalid_argument("The \"limit\" must be a whole number from 1 to 1000."));
        }
        request.max_uploads = value;
    }
    const auto page = uploads::list(store, bucket, request);
    if (!page) return error(no_such_bucket());
    nlohmann::json list = nlohmann::json::array();
    for (const uploads::ListEntry &entry : page->entries) {
        list.push_back({{"key", entry.key},
                        {"uploadId", entry.upload_id},
                        {"initiated", clock::iso8601(entry.initiated_ms)}});
    }
    nlohmann::json body = {{"uploads", std::move(list)}};
    if (page->truncated && !page->entries.empty()) {
        body["next"] = {{"key", page->entries.back().key}, {"uploadId", page->entries.back().upload_id}};
    }
    return ui::json_response(200, dump(body));
}

http::Response abort_upload(Store &store, const std::string &bucket, const std::string &key,
                            const std::string &upload_id) {
    if (!buckets::find(store, bucket)) return error(no_such_bucket());
    const auto upload = uploads::find(store, bucket, key, upload_id);
    if (!upload || uploads::abort(store, *upload) == uploads::Result::NoSuchUpload) return error(no_such_upload());
    return no_content();
}

// The decoded segments of a path under /api/, or nullopt when an escape is
// malformed. "/api/buckets/a%20b" gives {"buckets", "a b"}.
std::optional<std::vector<std::string>> api_segments(std::string_view rest) {
    std::vector<std::string> segments;
    while (true) {
        const std::size_t slash = rest.find('/');
        auto decoded = url::decode(rest.substr(0, slash), false);
        if (!decoded) return std::nullopt;
        segments.push_back(std::move(*decoded));
        if (slash == std::string_view::npos) break;
        rest.remove_prefix(slash + 1);
    }
    return segments;
}

// Passes the body to an inner exchange and adds the security headers to the
// response it gives, so no response from the UI service goes without them.
class SecuredExchange : public http::Exchange {
public:
    explicit SecuredExchange(ExchangePtr inner) : inner_(std::move(inner)) {}
    void on_data(std::string_view chunk) override { inner_->on_data(chunk); }
    http::Response on_end() override {
        http::Response response = inner_->on_end();
        ui::add_security_headers(response);
        return response;
    }
    void on_abort() override { inner_->on_abort(); }

private:
    ExchangePtr inner_;
};

} // namespace

std::unique_ptr<http::Exchange> UiService::begin(const http::Request &request) {
    return std::make_unique<SecuredExchange>(route(request));
}

std::unique_ptr<http::Exchange> UiService::route(const http::Request &request) {
    if (auto refused = ui::guard(request, scheme_)) return fixed(std::move(*refused));

    constexpr std::string_view kApi = "/api/";
    const std::string_view path = request.path;
    if (path.substr(0, kApi.size()) != kApi) return fixed(ui::serve_static(assets_, request));
    const auto segments = api_segments(path.substr(kApi.size()));
    if (!segments) return fixed(error(invalid_uri()));

    const std::string &method = request.method;
    const bool get = method == "GET" || method == "HEAD";
    Store &store = store_;
    const std::size_t n = segments->size();
    const std::string &first = (*segments)[0];

    if (n == 1 && first == "health") {
        if (get) return fixed(ui::json_response(200, R"({"status":"ok"})"));
        return fixed(method_not_allowed());
    }
    if (first == "buckets" && n == 1) {
        if (get) return fixed(list_buckets(store));
        if (method == "POST") {
            return std::make_unique<JsonBodyExchange>(
                [&store](std::string body) { return create_bucket(store, body); });
        }
        return fixed(method_not_allowed());
    }
    if (first == "buckets" && n >= 2 && !(*segments)[1].empty()) {
        const std::string bucket = (*segments)[1];
        if (n == 2) {
            if (get) return fixed(get_bucket(store, bucket));
            if (method == "DELETE") return after_body([&store, bucket] { return delete_bucket(store, bucket); });
            return fixed(method_not_allowed());
        }
        const std::string &sub = (*segments)[2];
        if (n == 3 && sub == "empty") {
            if (method == "POST") return after_body([&store, bucket] { return empty_bucket(store, bucket); });
            return fixed(method_not_allowed());
        }
        if (n == 3 && sub == "objects") {
            if (!get) return fixed(method_not_allowed());
            const auto query = url::Query::parse(request.query);
            if (!query) return fixed(error(invalid_uri()));
            return fixed(list_objects(store, bucket, *query));
        }
        if (n == 3 && sub == "meta") {
            if (!get && method != "PUT") return fixed(method_not_allowed());
            const auto query = url::Query::parse(request.query);
            if (!query) return fixed(error(invalid_uri()));
            auto key = key_param(*query);
            if (auto *e = std::get_if<S3Error>(&key)) return fixed(error(*e));
            std::string object_key = std::move(std::get<std::string>(key));
            if (get) return fixed(get_meta(store, bucket, object_key));
            return std::make_unique<JsonBodyExchange>([&store, bucket, object_key](std::string body) {
                return put_meta(store, bucket, object_key, body);
            });
        }
        if (n == 3 && sub == "object") {
            if (!get && method != "PUT") return fixed(method_not_allowed());
            const auto query = url::Query::parse(request.query);
            if (!query) return fixed(error(invalid_uri()));
            auto key = key_param(*query);
            if (auto *e = std::get_if<S3Error>(&key)) return fixed(error(*e));
            std::string object_key = std::move(std::get<std::string>(key));
            if (get) return fixed(get_object(store, bucket, object_key, method == "GET"));
            return put_object(store, request, bucket, std::move(object_key));
        }
        if (n == 3 && sub == "uploads") {
            if (!get && method != "DELETE") return fixed(method_not_allowed());
            const auto query = url::Query::parse(request.query);
            if (!query) return fixed(error(invalid_uri()));
            if (get) return fixed(list_uploads(store, bucket, *query));
            auto key = key_param(*query);
            if (auto *e = std::get_if<S3Error>(&key)) return fixed(error(*e));
            const auto upload_id = query->get("uploadId");
            if (!upload_id || upload_id->empty()) {
                return fixed(error(invalid_argument("The request must name an upload in an \"uploadId\" query parameter.")));
            }
            return after_body([&store, bucket, object_key = std::get<std::string>(key), id = *upload_id] {
                return abort_upload(store, bucket, object_key, id);
            });
        }
        if (n == 3 && sub == "delete") {
            if (method != "POST") return fixed(method_not_allowed());
            return std::make_unique<JsonBodyExchange>(
                [&store, bucket](std::string body) { return delete_objects(store, bucket, body); });
        }
        if (n == 3 && sub == "copy") {
            if (method != "POST") return fixed(method_not_allowed());
            return std::make_unique<JsonBodyExchange>(
                [&store, bucket](std::string body) { return copy_object(store, bucket, body); });
        }
        if (n == 3 && sub == "cors") {
            if (get) return fixed(get_cors(store, bucket));
            if (method == "DELETE") return after_body([&store, bucket] { return delete_cors(store, bucket); });
            if (method == "PUT") {
                return std::make_unique<JsonBodyExchange>(
                    [&store, bucket](std::string body) { return put_cors(store, bucket, body); });
            }
            return fixed(method_not_allowed());
        }
    }
    return fixed(ui::json_error(404, "NotFound", "Not found."));
}

} // namespace micros3
