#include "features/providers/infrastructure/foghub_repositories.hpp"
#include "features/providers/infrastructure/foghub_html.hpp"
#include "features/catalog/infrastructure/artwork_url.hpp"
#include "core/domain/repository_error.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <limits>
#include <set>

namespace fog::foghub {
namespace {
[[noreturn]] void fail(RepositoryErrorKind kind, const char* message) { throw RepositoryError(kind,message); }
bool clean(const std::string& value, std::size_t limit) {
    return !value.empty() && value.size() <= limit && std::none_of(value.begin(),value.end(),
        [](unsigned char c){ return c < 32 || c == 127; });
}
bool numericId(const std::string& id) {
    return !id.empty() && id.size() <= 20 && id.front() != '0' &&
        std::all_of(id.begin(),id.end(),[](unsigned char c){ return c >= '0' && c <= '9'; });
}
void requireId(const EntityId& id) {
    if (id.provider != ProviderId::FogHub || !numericId(id.value))
        fail(RepositoryErrorKind::InvalidRequest,"Invalid FogHub entity identifier");
}
void requirePage(int page, int size) {
    if (page < 1 || page > 10000 || size < 1 || size > 100)
        fail(RepositoryErrorKind::InvalidRequest,"Invalid FogHub page request");
}
std::string encode(const std::string& value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (unsigned char c : value) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') result += c;
        else { result += '%'; result += hex[c >> 4]; result += hex[c & 15]; }
    }
    return result;
}
Money money(const std::string& value, bool availableBalance = false) {
    if (value.empty() || value.size() > (availableBalance ? 128U : 18U))
        fail(RepositoryErrorKind::InvalidResponse,"Invalid FogHub amount");
    std::size_t i = value.front() == '-' ? 1 : 0;
    const bool negative = i != 0;
    std::int64_t whole = 0, fraction = 0;
    bool discardedNonzero = false;
    bool grouped = false;
    std::size_t groupDigits = 0;
    const auto start = i;
    while (i < value.size()) {
        if (value[i] >= '0' && value[i] <= '9') {
            whole = whole * 10 + value[i++] - '0';
            ++groupDigits;
            if (whole > 1000000000000LL) fail(RepositoryErrorKind::InvalidResponse,"Invalid FogHub amount");
        } else if (availableBalance && value[i] == ',') {
            // The balance endpoint formats thousands with ASCII commas. Verify
            // every group before ignoring separators; other money stays exact.
            if (!groupDigits || (grouped ? groupDigits != 3 : groupDigits > 3))
                fail(RepositoryErrorKind::InvalidResponse,"Invalid FogHub amount");
            grouped = true; groupDigits = 0; ++i;
        } else break;
    }
    if (i == start || (grouped && groupDigits != 3))
        fail(RepositoryErrorKind::InvalidResponse,"Invalid FogHub amount");
    if (i < value.size()) {
        if (value[i++] != '.' || i == value.size() || (!availableBalance && value.size()-i > 2))
            fail(RepositoryErrorKind::InvalidResponse,"Invalid FogHub amount");
        const auto digits = value.size()-i;
        const auto fractionStart = i;
        for (;i < value.size();++i) {
            if (value[i] < '0' || value[i] > '9') fail(RepositoryErrorKind::InvalidResponse,"Invalid FogHub amount");
            if (i-fractionStart < 2) fraction = fraction*10 + value[i]-'0';
            else if (value[i] != '0') discardedNonzero = true;
        }
        if (digits == 1) fraction *= 10;
    }
    // Available funds are rounded toward negative infinity, never upward.
    // Other monetary fields retain their exact, at-most-two-decimal contract.
    const auto minor = whole*100+fraction;
    return {negative ? -minor-(discardedNonzero ? 1 : 0) : minor,"RUB"};
}
std::string balanceShape(const nlohmann::json& data) {
    if (!data.is_object()) return "type=response-invalid length=0 decimal_digits=0";
    const auto found = data.find("balance");
    if (found == data.end()) return "type=missing length=0 decimal_digits=0";
    std::size_t length = 0, decimals = 0;
    if (found->is_string()) {
        const auto& value = found->get_ref<const std::string&>();
        length = value.size();
        const auto point = value.find('.');
        if (point != std::string::npos)
            for (auto i=point+1;i<value.size() && value[i]>='0' && value[i]<='9';++i) ++decimals;
    }
    // type_name is library-controlled. Never include a response value or body.
    return std::string("type=")+found->type_name()+" length="+std::to_string(length)+
        " decimal_digits="+std::to_string(decimals);
}
std::string relativeLocation(const std::string& location) {
    static const std::string origin = "https://foghub.ru";
    std::string path = location;
    if (path.rfind(origin+"/",0) == 0) path.erase(0,origin.size());
    if (!clean(path,4096) || path[0] != '/' || path.rfind("//",0) == 0 || path.find_first_of("\\#") != std::string::npos)
        fail(RepositoryErrorKind::InvalidResponse,"Unexpected FogHub redirect");
    return path;
}
std::string route(const std::string& path) { return path.substr(0,path.find('?')); }
void successful(const WebResponse& response) {
    if (response.status == 401) fail(RepositoryErrorKind::NotAuthenticated,"FogHub sign-in required");
    if (response.status == 403 || response.status == 429 || response.status >= 500)
        fail(RepositoryErrorKind::Unavailable,"FogHub is temporarily unavailable");
    if (response.status != 200) fail(RepositoryErrorKind::InvalidResponse,"Unexpected FogHub response");
}
template<class F> auto transportCall(F&& call, bool mutation = false) -> decltype(call()) {
    try { return call(); }
    catch (const TransportError& error) {
        switch (error.kind()) {
            case TransportFailure::Unsupported:
                fail(RepositoryErrorKind::Unsupported,"FogHub transport operation is unsupported");
            case TransportFailure::InvalidRequest: case TransportFailure::CookieRejected:
                fail(RepositoryErrorKind::InvalidRequest,"Invalid FogHub transport request");
            case TransportFailure::NotSubmitted:
                if (mutation) fail(RepositoryErrorKind::NotSubmitted,"FogHub request was not dispatched");
                fail(RepositoryErrorKind::NetworkFailure,"FogHub read failed before a response");
            case TransportFailure::ResponseTooLarge:
                fail(RepositoryErrorKind::InvalidResponse,"FogHub response is too large");
            default: fail(RepositoryErrorKind::NetworkFailure,"FogHub connection failed");
        }
    }
}
void htmlResponse(const WebResponse& response) {
    if (response.contentType.rfind("text/html",0) != 0)
        fail(RepositoryErrorKind::InvalidResponse,"Expected FogHub HTML page");
}
template<class Parser> auto verifiedAuthPage(const std::string& body, Parser parser, const char* failure)
    -> decltype(parser(body)) {
    try { return parser(body); }
    catch (const RepositoryError& error) {
        if (error.kind() != RepositoryErrorKind::InvalidResponse) throw;
        fail(RepositoryErrorKind::InvalidResponse, failure);
    }
}
using Json = nlohmann::json;

[[noreturn]] void invalidGamerResponse() {
    fail(RepositoryErrorKind::InvalidResponse, "Invalid FogHub Gamer API response");
}
const Json& gamerField(const Json& data, const char* name) {
    const auto field = data.find(name);
    if (field == data.end()) invalidGamerResponse();
    return *field;
}
std::string gamerText(const Json& data, const char* name, bool required = false, std::size_t limit = 4096) {
    const auto field = data.find(name);
    if (field == data.end() || field->is_null()) {
        if (required) invalidGamerResponse();
        return {};
    }
    if (!field->is_string()) invalidGamerResponse();
    const auto& value = field->get_ref<const std::string&>();
    if (value.size() > limit || (required && value.empty())) invalidGamerResponse();
    return value;
}
std::optional<std::int64_t> gamerNumber(const Json& data, const char* name) {
    const auto field = data.find(name);
    if (field == data.end() || field->is_null()) return {};
    if (!field->is_number_integer() || (field->is_number_unsigned() &&
        field->get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())))
        invalidGamerResponse();
    return field->get<std::int64_t>();
}
std::int64_t requiredGamerNumber(const Json& data, const char* name) {
    const auto value = gamerNumber(data, name);
    if (!value) invalidGamerResponse();
    return *value;
}
bool gamerFlag(const Json& data, const char* name) {
    const auto& field = gamerField(data, name);
    if (!field.is_boolean()) invalidGamerResponse();
    return field.get<bool>();
}
std::string gamerId(const Json& data, const char* name = "id") {
    const auto id = requiredGamerNumber(data, name);
    if (id <= 0) invalidGamerResponse();
    return std::to_string(id);
}
const Json& gamerResult(const Json& data, const char* name) {
    if (gamerText(data, "result", true) != "success") invalidGamerResponse();
    const auto& result = gamerField(data, name);
    if (!result.is_object()) invalidGamerResponse();
    return result;
}
std::string rubles(std::int64_t minor) {
    auto result = std::to_string(minor / 100);
    const auto fraction = minor < 0 ? -(minor % 100) : minor % 100;
    if (minor < 0 && minor > -100) result.insert(0, "-");
    if (fraction > 0) {
        result += fraction < 10 ? ".0" : ".";
        result += std::to_string(fraction);
    }
    return result;
}
// The API timestamps use the same service clock. Its numeric duration
// field has no documented unit, so show elapsed minutes from the timestamps.
std::optional<std::int64_t> gamerTime(const std::string& text) {
    const bool seconds = text.size() == 19;
    if ((!seconds && text.size() != 16) || text[2] != '.' || text[5] != '.' || text[10] != ' ' ||
        text[13] != ':' || (seconds && text[16] != ':')) return {};
    const auto part = [&](std::size_t start, std::size_t count) -> int {
        int value = 0;
        for (std::size_t i = start; i < start + count; ++i) {
            if (text[i] < '0' || text[i] > '9') return -1;
            value = value * 10 + text[i] - '0';
        }
        return value;
    };
    const int year = part(6, 4), month = part(3, 2), day = part(0, 2);
    const int hour = part(11, 2), minute = part(14, 2), second = seconds ? part(17, 2) : 0;
    if (year < 1 || month < 1 || month > 12 || day < 1 ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) return {};
    constexpr int daysBeforeMonth[] = {0,31,59,90,120,151,181,212,243,273,304,334,365};
    const bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    if (day > daysBeforeMonth[month] - daysBeforeMonth[month - 1] + (month == 2 && leap ? 1 : 0)) return {};
    const std::int64_t previousYears = year - 1;
    const auto days = previousYears * 365 + previousYears / 4 - previousYears / 100 + previousYears / 400
        + daysBeforeMonth[month - 1] + (leap && month > 2 ? 1 : 0) + day - 1;
    return days * 86400 + hour * 3600 + minute * 60 + second;
}
struct GamerPage {
    const Json& items;
    std::int64_t total;
    std::int64_t pages;
};
GamerPage gamerPage(const Json& data, int page, int size) {
    const auto& items = gamerField(data, "items");
    const auto& meta = gamerField(data, "_meta");
    const auto total = requiredGamerNumber(meta, "totalCount");
    const auto pages = requiredGamerNumber(meta, "pageCount");
    const auto actual = requiredGamerNumber(meta, "currentPage");
    const auto last = std::max<std::int64_t>(1, pages);
    if (!items.is_array() || total < 0 || total > 1000000 ||
        pages != (total + size - 1) / size || actual != std::min<std::int64_t>(page, last) ||
        requiredGamerNumber(meta, "perPage") != size ||
        items.size() != static_cast<std::size_t>(std::min<std::int64_t>(size, total - (actual - 1) * size)))
        invalidGamerResponse();
    return {items, total, pages};
}
std::string gamerPageQuery(int page, int size) {
    return "?page=" + std::to_string(page) + "&per-page=" + std::to_string(size);
}
UserProfile gamerProfile(const Json& user) {
    const auto login = gamerText(user, "login", true, 250);
    if (!clean(login, 250)) invalidGamerResponse();
    UserProfile profile{{ProviderId::FogHub, "login:" + login}, login, {}};
    if (const auto balance = gamerNumber(user, "balance")) profile.balance = Money{*balance, "RUB"};
    return profile;
}
Game gamerGame(const Json& row) {
    Game game;
    game.id = {ProviderId::FogHub, gamerId(row)};
    game.name = gamerText(row, "name", true);
    game.description = gamerText(row, "description", false, 64 * 1024);
    if (const auto rating = gamerNumber(row, "rating_metacritic"); rating && *rating > 0)
        game.rating = std::to_string(*rating);
    for (const auto* key : {"url_image", "url_capsule_image"}) {
        auto art = fogHubArtworkUrl(gamerText(row, key));
        if (!art.empty() && std::find(game.artworkUrls.begin(), game.artworkUrls.end(), art) == game.artworkUrls.end())
            game.artworkUrls.push_back(std::move(art));
    }
    return game;
}
Computer gamerComputer(const Json& row) {
    Computer pc;
    pc.id = {ProviderId::FogHub, gamerId(row)};
    pc.name = gamerText(row, "name", true);
    pc.cpu = gamerText(row, "cpu");
    pc.gpu = gamerText(row, "gpu");
    if (const auto ram = gamerNumber(row, "ram"); ram && *ram > 0) pc.ram = std::to_string(*ram);
    if (const auto ping = gamerNumber(row, "ping"); ping && *ping >= 0 && *ping <= std::numeric_limits<int>::max())
        pc.providerPingMs = static_cast<int>(*ping);
    if (const auto price = gamerNumber(row, "price"); price && *price >= 0) {
        pc.hourlyPrice = Money{*price, "RUB"};
        pc.price = rubles(*price);
    }
    const auto status = requiredGamerNumber(row, "status");
    if (status == 1) pc.availability = Availability::Online;
    else if (status == 5) pc.availability = Availability::Busy;
    else if (status == 0) pc.availability = Availability::Offline;
    pc.listed = true;
    pc.launchable = pc.availability == Availability::Online && pc.hourlyPrice && pc.hourlyPrice->minorUnits > 0;
    return pc;
}
RepositoryErrorKind gamerErrorKind(long status) {
    if (status == 401) return RepositoryErrorKind::NotAuthenticated;
    if (status == 400 || status == 422) return RepositoryErrorKind::InvalidRequest;
    if (status == 403 || status == 404 || status == 429 || status >= 500) return RepositoryErrorKind::Unavailable;
    return RepositoryErrorKind::InvalidResponse;
}
const char* gamerErrorMessage(long status) {
    if (status == 401) return "FogHub sign-in failed or expired";
    if (status == 400 || status == 422) return "FogHub rejected the request data";
    if (status == 403) return "FogHub refused this operation";
    if (status == 404) return "FogHub resource is unavailable";
    if (status == 429) return "Too many FogHub requests";
    if (status >= 500) return "FogHub is temporarily unavailable";
    return "Unexpected FogHub response";
}
Game mapGame(const GameRow& row) {
    Game game;
    game.id = {ProviderId::FogHub,row.id}; game.name = row.name;
    if (!row.imageUrl.empty()) game.artworkUrls.push_back(row.imageUrl.front() == '/' ? "https://foghub.ru"+row.imageUrl : row.imageUrl);
    return game;
}
template<class Row, class Loader> std::vector<Row> catalogPage(int page, int size, Loader&& load) {
    // FogHub's Yii lists use 24 rows even when a different per-page is supplied.
    constexpr std::size_t nativeSize = 24;
    const std::size_t offset = static_cast<std::size_t>(page-1)*size;
    std::size_t nativePage = offset/nativeSize+1;
    std::vector<Row> result;
    std::set<std::string> ids;
    std::optional<std::size_t> total;
    while (result.size() < static_cast<std::size_t>(size)) {
        const auto data = load(nativePage);
        if (total && *total != data.totalItems) fail(RepositoryErrorKind::InvalidResponse,"FogHub catalog changed during reading");
        total = data.totalItems;
        if (offset >= *total) return {};
        const auto first = (nativePage-1)*nativeSize;
        if (data.firstIndex != first || first >= *total || data.rows.size() != std::min(nativeSize,*total-first))
            fail(RepositoryErrorKind::InvalidResponse,"Unexpected FogHub catalog page range");
        for (const auto& row : data.rows)
            if (!ids.insert(row.id).second) fail(RepositoryErrorKind::InvalidResponse,"Duplicate FogHub catalog identifier");
        const auto skip = result.empty() ? offset-first : 0;
        for (std::size_t i=skip;i<data.rows.size() && result.size()<static_cast<std::size_t>(size);++i) {
            result.push_back(data.rows[i]);
        }
        if (data.nextPath.empty()) break;
        ++nativePage;
    }
    return result;
}
}

GamerApiError::GamerApiError(long status, Json details)
    : RepositoryError(gamerErrorKind(status), gamerErrorMessage(status)), status_(status), details_(std::move(details)) {}

Session::Session(WebTransport& transport, CookieStore& storage, Diagnostic diagnostic)
    : transport_(transport),storage_(storage),diagnostic_(std::move(diagnostic)) {}
void Session::balanceDiagnostic(const std::string& message) const noexcept {
    try { if (diagnostic_) diagnostic_("FogHub balance: "+message); } catch (...) {}
}
void Session::validateLogin(const LoginRequest& request) const {
    if (!clean(request.identifier,128) || !clean(request.secret,1024))
        fail(RepositoryErrorKind::InvalidRequest,"Enter FogHub login and password");
}
void Session::invalidate(bool removeSaved) {
    authenticated_.store(false);
    auth_.state = AuthState::SignedOut; auth_.account = {ProviderId::FogHub,{}}; ++auth_.generation;
    if (usesGamerApi()) {
        bearerToken_.clear();
        gamerUserId_.clear();
        clearChallenge();
    } else transportCall([&]{ transport_.clearCookies(); });
    if (removeSaved) {
        try { storage_.clear(); storageError_.clear(); }
        catch (...) { storageError_ = "Cannot remove saved FogHub sign-in"; fail(RepositoryErrorKind::StorageFailure,"Cannot remove saved FogHub sign-in"); }
    }
}
void Session::accept(const UserProfile& profile) {
    auth_.account = profile.account; auth_.state = AuthState::Authenticated; ++auth_.generation;
    authenticated_.store(true);
}
void Session::persist() {
    try {
        if (usesGamerApi()) storage_.save({auth_.account.value, {}, bearerToken_});
        else storage_.save({auth_.account.value, transport_.cookies()});
        storageError_.clear();
    }
    catch (...) { storageError_ = "FogHub sign-in is active but could not be saved"; }
}
Json Session::requestGamer(const std::string& path, const std::optional<Json>& body, const std::string& token) {
    std::string bytes;
    if (body) {
        try { bytes = body->dump(); }
        catch (const Json::exception&) { fail(RepositoryErrorKind::NotSubmitted, "Invalid FogHub request encoding"); }
    }
    const auto response = transportCall([&] {
        return transport_.gamerRequest(path, body ? &bytes : nullptr, token);
    }, body.has_value());
    Json parsed;
    const auto type = response.contentType.substr(0, response.contentType.find(';'));
    if (type == "application/json") {
        parsed = Json::parse(response.body, [](int depth, Json::parse_event_t, Json&) {
            if (depth > 32) invalidGamerResponse();
            return true;
        }, false);
    }
    if (response.status != 200) throw GamerApiError(response.status, parsed.is_object() ? std::move(parsed) : Json::object());
    if (!parsed.is_object()) invalidGamerResponse();
    return parsed;
}

Json Session::gamerApi(const std::string& path, const std::optional<Json>& body) {
    if (!authenticated() || bearerToken_.empty())
        fail(RepositoryErrorKind::NotAuthenticated, "FogHub sign-in required");
    try { return requestGamer(path, body, bearerToken_); }
    catch (const GamerApiError& error) {
        if (error.status() == 401) invalidate(true);
        throw;
    }
}

void Session::clearChallenge() noexcept {
    twoFactorToken_.clear();
    twoFactorExpires_ = {};
    twoFactorAttempts_ = 0;
}

AuthResult Session::acceptGamerLogin(const Json& data) {
    auto issuedToken = gamerText(data, "token", true);
    if (!validGamerToken(issuedToken) || gamerText(data, "token_type", true) != "Bearer")
        invalidGamerResponse();
    const auto& issuedUser = gamerResult(data, "user");
    const auto checked = requestGamer("/gamer/user/me", {}, issuedToken);
    const auto& user = gamerResult(checked, "user");
    const auto id = gamerId(user);
    const auto profile = gamerProfile(user);
    if (id != gamerId(issuedUser) || profile.account != gamerProfile(issuedUser).account)
        fail(RepositoryErrorKind::NotAuthenticated, "FogHub token account does not match");
    bearerToken_ = std::move(issuedToken);
    gamerUserId_ = id;
    clearChallenge();
    accept(profile);
    persist();
    return {AuthStep::Success, auth_, {}};
}

UserProfile Session::verifiedGamerProfile() {
    const auto data = requestGamer("/gamer/user/me", {}, bearerToken_);
    const auto& user = gamerResult(data, "user");
    const auto id = gamerId(user);
    if (!gamerUserId_.empty() && gamerUserId_ != id)
        fail(RepositoryErrorKind::NotAuthenticated, "FogHub account changed");
    auto profile = gamerProfile(user);
    gamerUserId_ = id;
    return profile;
}
WebResponse Session::get(const std::string& path, bool requiresAuth) {
    if (requiresAuth && !authenticated()) fail(RepositoryErrorKind::NotAuthenticated,"FogHub sign-in required");
    std::string next = path;
    for (int attempt=0; attempt<4; ++attempt) {
        auto response = transportCall([&]{ return transport_.get(next); });
        if (response.status == 301 || response.status == 302 || response.status == 303 || response.status == 307 || response.status == 308) {
            next = relativeLocation(response.location);
            if (route(next) == "/site/login" && route(path) != "/site/login")
                fail(RepositoryErrorKind::NotAuthenticated,"FogHub sign-in required");
            if (route(next) != route(path)) fail(RepositoryErrorKind::InvalidResponse,"Unexpected FogHub redirect");
            continue;
        }
        successful(response); return response;
    }
    fail(RepositoryErrorKind::InvalidResponse,"Too many FogHub redirects");
}
UserProfile Session::verifiedProfile() {
    if (usesGamerApi()) return verifiedGamerProfile();
    const auto response = get("/user/info",false); htmlResponse(response);
    const auto page = verifiedAuthPage(response.body, parseAccount,
        "FogHub page could not be verified (stage=account)");
    UserProfile profile{{ProviderId::FogHub,page.accountId},page.displayName,{}};
    std::string shape = "type=unread length=0 decimal_digits=0";
    try {
        const auto balance = get("/user/balance",false);
        if (balance.contentType.rfind("application/json",0) != 0)
            fail(RepositoryErrorKind::InvalidResponse,"Expected FogHub balance response");
        const auto data = nlohmann::json::parse(balance.body,nullptr,false);
        shape = balanceShape(data);
        if (!data.is_object() || !data.contains("balance") || !data["balance"].is_string())
            fail(RepositoryErrorKind::InvalidResponse,"Invalid FogHub balance response");
        profile.balance = money(data["balance"].get_ref<const std::string&>(),true);
        balanceDiagnostic("status=available "+shape);
    } catch (const RepositoryError& error) {
        // A verified account is independent of this optional balance endpoint.
        // Explicit session expiry must still invalidate authentication.
        balanceDiagnostic(std::string("status=unavailable reason=")+repositoryErrorKindName(error.kind())+" "+shape);
        if (error.kind() == RepositoryErrorKind::NotAuthenticated) throw;
    }
    return profile;
}
AuthResult Session::login(const LoginRequest& request) {
    validateLogin(request);
    invalidate(true);
    if (usesGamerApi()) {
        const auto data = requestGamer("/gamer/user/login", Json{{"login", request.identifier}, {"password", request.secret}}, {});
        if (gamerText(data, "result", true) != "2fa_required") return acceptGamerLogin(data);
        const auto token = gamerText(data, "two_factor_token", true);
        const auto expires = gamerNumber(data, "expires_in").value_or(300);
        if (!gamerFlag(data, "requires_2fa") || !clean(token, 4096) || expires < 1 || expires > 300)
            invalidGamerResponse();
        twoFactorToken_ = token;
        twoFactorExpires_ = std::chrono::steady_clock::now() + std::chrono::seconds(expires);
        return {AuthStep::Otp, auth_, {}};
    }
    try {
        const auto response = get("/site/login",false); htmlResponse(response);
        const auto form = verifiedAuthPage(response.body, parseLogin,
            "FogHub page could not be verified (stage=login-form)");
        const Query fields{{"_csrf",form.csrf},{"LoginForm[username]",request.identifier},
            {"LoginForm[password]",request.secret},{"LoginForm[rememberMe]","1"}};
        const auto submitted = transportCall([&]{ return transport_.submitLogin(fields); },true);
        if (submitted.status == 301 || submitted.status == 302 || submitted.status == 303) {
            // Validate the destination, but authenticate via a fresh profile read.
            const auto destination = route(relativeLocation(submitted.location));
            if (destination != "/" && destination != "/site/index" && destination != "/user/info" && destination != "/site/login")
                fail(RepositoryErrorKind::InvalidResponse,"Unexpected FogHub login redirect");
        } else successful(submitted);
        const auto profile = verifiedProfile();
        accept(profile); persist();
        return {AuthStep::Success,auth_,{}};
    } catch (...) { invalidate(false); throw; }
}
AuthResult Session::answer(const AuthAnswer& answer) {
    if (!usesGamerApi()) fail(RepositoryErrorKind::Unsupported, "FogHub requires login and password");
    if (answer.step != AuthStep::Otp || answer.value.empty() || answer.value.size() > 12 ||
        !std::all_of(answer.value.begin(), answer.value.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
        fail(RepositoryErrorKind::InvalidRequest, "Enter the FogHub verification code");
    if (twoFactorToken_.empty() || std::chrono::steady_clock::now() >= twoFactorExpires_) {
        clearChallenge();
        return {AuthStep::Restart, auth_, {}};
    }
    ++twoFactorAttempts_;
    try {
        const auto response = requestGamer("/gamer/user/login-2fa",
            Json{{"two_factor_token", twoFactorToken_}, {"code", answer.value}}, {});
        clearChallenge();
        return acceptGamerLogin(response);
    } catch (const GamerApiError& error) {
        if (error.status() == 429 || twoFactorAttempts_ >= 5) {
            clearChallenge();
            return {AuthStep::Restart, auth_, {}};
        }
        if (error.status() == 401 && !twoFactorToken_.empty())
            fail(RepositoryErrorKind::InvalidRequest, "FogHub verification code was rejected");
        throw;
    } catch (...) {
        if (twoFactorAttempts_ >= 5) clearChallenge();
        throw;
    }
}
RestoreAuthResult Session::restore() {
    invalidate(false);
    std::optional<SavedCookies> saved;
    try { saved = storage_.load(); }
    catch (...) { storageError_ = "Cannot read saved FogHub sign-in"; fail(RepositoryErrorKind::StorageFailure,"Cannot read saved FogHub sign-in"); }
    if (!saved) return {false};
    try {
        if (usesGamerApi()) {
            if (saved->bearerToken.empty()) return {false}; // The legacy cookie cannot authenticate Gamer API requests.
            if (!validGamerToken(saved->bearerToken))
                fail(RepositoryErrorKind::StorageFailure, "Saved FogHub token is invalid");
            bearerToken_ = std::move(saved->bearerToken);
        } else {
            if (!saved->bearerToken.empty()) return {false};
            try { transportCall([&]{ transport_.restoreCookies(saved->cookies); }); }
            catch (const RepositoryError& error) {
                if (error.kind() != RepositoryErrorKind::InvalidRequest) throw;
                storageError_ = "Saved FogHub cookies are invalid";
                fail(RepositoryErrorKind::StorageFailure,"Saved FogHub cookies are invalid");
            }
        }
        const auto profile = verifiedProfile();
        if (profile.account.value != saved->account) {
            invalidate(true);
            fail(RepositoryErrorKind::NotAuthenticated,"Saved FogHub account does not match");
        }
        accept(profile);
        if (!usesGamerApi()) persist();
        else storageError_.clear();
        return {true};
    } catch (const RepositoryError& error) {
        invalidate(error.kind() == RepositoryErrorKind::NotAuthenticated);
        if (error.kind() == RepositoryErrorKind::NotAuthenticated) return {false};
        throw;
    }
}
void Session::forget() { invalidate(true); }
UserProfile Session::profile() {
    if (!authenticated()) fail(RepositoryErrorKind::NotAuthenticated,"FogHub sign-in required");
    try {
        auto profile = verifiedProfile();
        if (profile.account != auth_.account) fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed");
        if (!usesGamerApi()) persist();
        return profile;
    } catch (const RepositoryError& error) {
        if (error.kind() == RepositoryErrorKind::NotAuthenticated) invalidate(true);
        throw;
    }
}
Session::OwnHistory Session::ownHistory() {
    // Also verifies the account attached to the cookie session before reading its history.
    const auto profile = this->profile();
    try {
        OwnHistory result;
        result.owner = auth_;
        result.balance = profile.balance;
        std::set<std::string> ids, paths;
        std::string next = "/session/list";
        std::optional<std::size_t> expected;
        std::size_t evidenceBytes = 0;
        while (!next.empty()) {
            if (paths.size() >= 100 || !paths.insert(next).second)
                fail(RepositoryErrorKind::InvalidResponse,"Incomplete FogHub history pagination");
            const auto response = get(next,true); htmlResponse(response);
            if (response.body.size() > 8*1024*1024-evidenceBytes)
                fail(RepositoryErrorKind::InvalidResponse,"FogHub history evidence limit exceeded");
            evidenceBytes += response.body.size();
            const auto page = parseHistory(response.body);
            if (page.totalItems > 10000 || (expected && *expected != page.totalItems))
                fail(RepositoryErrorKind::InvalidResponse,"FogHub history changed during reading");
            expected = page.totalItems;
            for (const auto& row : page.rows) {
                if (!ids.insert(row.id).second) fail(RepositoryErrorKind::InvalidResponse,"Duplicate FogHub rental identifier");
                // Validate amounts for both read-only and rental consumers.
                money(row.amount);
                result.rowPages.emplace(row.id,result.pages.size());
                result.rows.push_back(row);
            }
            result.pages.push_back(response.body);
            next = page.nextPath;
            if (!next.empty() && route(relativeLocation(next)) != "/session/list")
                fail(RepositoryErrorKind::InvalidResponse,"Unexpected FogHub history pagination");
        }
        if (!expected || result.rows.size() != *expected) fail(RepositoryErrorKind::InvalidResponse,"Incomplete FogHub history");
        persist(); return result;
    } catch (const RepositoryError& error) {
        if (error.kind() == RepositoryErrorKind::NotAuthenticated) invalidate(true);
        throw;
    }
}
std::vector<Json> Session::gamerSessions(bool activeOnly) {
    std::vector<Json> result;
    std::set<std::string> ids;
    constexpr int size = 100;
    constexpr int maxPages = 100;
    std::optional<std::int64_t> expectedTotal;
    std::size_t evidenceBytes = 0;
    for (int page = 1; page <= maxPages; ++page) {
        const auto data = gamerApi("/gamer/session" + gamerPageQuery(page, size) + (activeOnly ? "&status=1" : ""));
        const auto batch = gamerPage(data, page, size);
        if (batch.pages > maxPages || (expectedTotal && batch.total != *expectedTotal))
            invalidGamerResponse();
        expectedTotal = batch.total;
        for (const auto& row : batch.items) {
            const auto id = gamerId(row);
            (void)gamerId(row, "pc_id");
            if (!ids.insert(id).second || (activeOnly && requiredGamerNumber(row, "status") != 1))
                invalidGamerResponse();
            evidenceBytes += row.dump().size();
            if (evidenceBytes > 8 * 1024 * 1024) invalidGamerResponse();
            result.push_back(row);
        }
        if (page >= batch.pages) return result;
    }
    invalidGamerResponse();
}
std::vector<HistoryEntry> Session::history() {
    std::vector<HistoryEntry> result;
    if (usesGamerApi()) {
        (void)profile();
        for (const auto& row : gamerSessions()) {
            HistoryEntry entry;
            entry.id = {ProviderId::FogHub, gamerId(row)};
            entry.computerId = {ProviderId::FogHub, gamerId(row, "pc_id")};
            entry.computerName = gamerText(row, "pc_name");
            entry.startedAt = gamerText(row, "date_start", true);
            entry.finishedAt = gamerText(row, "date_end");
            if (const auto amount = gamerNumber(row, "income_gamer")) {
                entry.total = Money{*amount, "RUB"};
                entry.amount = rubles(*amount);
            }
            const auto status = requiredGamerNumber(row, "status");
            if (status == 1 && entry.finishedAt.empty()) entry.status = HistoryStatus::Active;
            else if (status == 2 && !entry.finishedAt.empty()) {
                entry.status = HistoryStatus::Finished;
                const auto start = gamerTime(entry.startedAt);
                const auto end = gamerTime(entry.finishedAt);
                if (start && end && *end >= *start) entry.durationMinutes = std::to_string((*end - *start) / 60);
            }
            result.push_back(std::move(entry));
        }
        return result;
    }
    const auto snapshot = ownHistory();
    for (const auto& row : snapshot.rows) {
        HistoryEntry entry;
        entry.id = {ProviderId::FogHub,row.id}; entry.computerId = {ProviderId::FogHub,row.computerId};
        entry.computerName = row.computerName; entry.startedAt = row.startedAt;
        entry.finishedAt = row.finishedAt; entry.durationMinutes = row.durationMinutes;
        entry.amount = row.amount; entry.total = money(row.amount);
        entry.status = row.state == HistoryState::Active ? HistoryStatus::Active :
            row.state == HistoryState::Finished ? HistoryStatus::Finished : HistoryStatus::Unknown;
        result.push_back(std::move(entry));
    }
    return result;
}
std::string Session::readRentalPage(const std::string& path) {
    if (!authenticated()) fail(RepositoryErrorKind::NotAuthenticated,"FogHub sign-in required");
    // A rental page must correspond to this exact PC query. Do not let a
    // same-route redirect silently change its identity or replay a command.
    try {
        const auto response = transportCall([&]{ return transport_.get(path); });
        if ((response.status == 301 || response.status == 302 || response.status == 303 ||
             response.status == 307 || response.status == 308) && route(relativeLocation(response.location)) == "/site/login")
            fail(RepositoryErrorKind::NotAuthenticated,"FogHub sign-in required");
        successful(response); htmlResponse(response); return response.body;
    } catch (const RepositoryError& error) {
        if (error.kind() == RepositoryErrorKind::NotAuthenticated) invalidate(true);
        throw;
    }
}
WebResponse Session::submitPairing(const std::string& computer,const Query& fields,bool freshPair) {
    if (!authenticated()) fail(RepositoryErrorKind::NotAuthenticated,"FogHub sign-in required");
    return transportCall([&]{ return transport_.submitPairing(computer,fields,freshPair); },true);
}
WebResponse Session::closeRental(const std::string& rental) {
    if (!authenticated()) fail(RepositoryErrorKind::NotAuthenticated,"FogHub sign-in required");
    return transportCall([&]{ return transport_.closeRental(rental); },true);
}
WebResponse Session::submitSessionRating(const std::string& rental,const Query& fields) {
    if (!authenticated()) fail(RepositoryErrorKind::NotAuthenticated,"FogHub sign-in required");
    return transportCall([&]{ return transport_.submitSessionRating(rental,fields); },true);
}
std::string Session::readPublic(const std::string& path) {
    const auto response = get(path,false); htmlResponse(response); return response.body;
}

Page<Game> Catalog::games(const GameQuery& query) {
    requirePage(query.page,query.pageSize);
    if (query.genreId != 0) fail(RepositoryErrorKind::Unsupported,"FogHub genre mapping is not available");
    if (!query.search.empty() && !clean(query.search,256)) fail(RepositoryErrorKind::InvalidRequest,"Invalid FogHub search");
    if (session_.usesGamerApi()) {
        // The catalog name filter supports pagination and short search terms.
        const auto data = session_.requestGamer("/gamer/game" + gamerPageQuery(query.page, query.pageSize) +
            (query.search.empty() ? "" : "&name=" + encode(query.search)), {}, {});
        const auto batch = gamerPage(data, query.page, query.pageSize);
        Page<Game> result;
        std::set<EntityId> ids;
        if (query.page > batch.pages) return result;
        for (const auto& row : batch.items) {
            auto game = gamerGame(row);
            if (!ids.insert(game.id).second) invalidGamerResponse();
            result.items.push_back(std::move(game));
        }
        return result;
    }
    if (!query.search.empty()) fail(RepositoryErrorKind::Unsupported,"FogHub game matching is not available");
    const auto rows = catalogPage<GameRow>(query.page,query.pageSize,[&](std::size_t nativePage) {
        return parseGames(session_.readPublic("/game/list?page="+std::to_string(nativePage)+"&per-page=24"));
    });
    Page<Game> result;
    for (const auto& row : rows) result.items.push_back(mapGame(row));
    return result;
}
Game Catalog::game(const EntityId& id) {
    requireId(id);
    if (session_.usesGamerApi()) {
        const auto data = session_.requestGamer("/gamer/game/view?id=" + id.value, {}, {});
        auto game = gamerGame(gamerResult(data, "game"));
        if (game.id != id) invalidGamerResponse();
        return game;
    }
    return mapGame(parseComputers(session_.readPublic("/game/preview?id="+encode(id.value)),id.value).game);
}
Page<Computer> Catalog::computers(const ComputerQuery& query) {
    requirePage(query.page,query.pageSize);
    if (query.ownSteamAccount) fail(RepositoryErrorKind::Unsupported,"FogHub account filter is not available");
    if (session_.usesGamerApi()) {
        if (!query.gameId.empty()) requireId(query.gameId);
        const auto data = session_.requestGamer("/gamer/pc" + gamerPageQuery(query.page, query.pageSize) +
            (query.gameId.empty() ? "" : "&gameId=" + query.gameId.value), {}, {});
        const auto batch = gamerPage(data, query.page, query.pageSize);
        Page<Computer> result;
        std::set<EntityId> ids;
        if (query.page > batch.pages) return result;
        for (const auto& row : batch.items) {
            auto pc = gamerComputer(row);
            if (!ids.insert(pc.id).second) invalidGamerResponse();
            result.items.push_back(std::move(pc));
        }
        return result;
    }
    requireId(query.gameId);
    const auto rows = catalogPage<ComputerRow>(query.page,query.pageSize,[&](std::size_t nativePage) {
        return parseComputers(session_.readPublic("/game/preview?id="+encode(query.gameId.value)+
            "&page="+std::to_string(nativePage)+"&per-page=24"),query.gameId.value);
    });
    Page<Computer> result;
    for (const auto& row : rows) {
        Computer computer;
        computer.id = {ProviderId::FogHub,row.id}; computer.name = row.name;
        computer.listed = true;
        computer.availability = row.busy ? Availability::Busy : row.online ? Availability::Online : Availability::Offline;
        if (!row.pricePerHour.empty()) {
            computer.hourlyPrice = money(row.pricePerHour);
            if (computer.hourlyPrice->minorUnits < 0) fail(RepositoryErrorKind::InvalidResponse,"Invalid FogHub hourly price");
            computer.price = row.pricePerHour;
        }
        // Reading availability is not permission to launch a paid session.
        computer.launchable = false;
        result.items.push_back(std::move(computer));
    }
    return result;
}
AutomaticComputers Catalog::recommend(const ComputerQuery&) { fail(RepositoryErrorKind::Unsupported,"FogHub recommendations are not available"); }
std::optional<Computer> Catalog::computer(const EntityId& id) {
    requireId(id);
    if (!session_.usesGamerApi())
        fail(RepositoryErrorKind::Unsupported, "FogHub Gamer API is unavailable");
    const auto path = "/gamer/pc/view?id=" + id.value;
    const bool authenticated = session_.authenticated();
    try {
        const auto data = authenticated ? session_.gamerApi(path) : session_.requestGamer(path, {}, {});
        auto pc = gamerComputer(gamerResult(data, "pc"));
        if (pc.id != id) invalidGamerResponse();
        if (authenticated && !gamerFlag(data, "can_play")) pc.launchable = false;
        return pc;
    } catch (const GamerApiError& error) {
        if (error.status() == 404) return {};
        throw;
    }
}
std::vector<Computer> Catalog::playStationComputers(const CatalogProgress&,const CatalogCancellation&) {
    return {};
}
ReadRepositories::ReadRepositories(const std::string& cookiePath) : transport_(makeGamerTransport()),storage_(makeCookieStore(cookiePath)),
    session_(*transport_,*storage_),auth_(session_),account_(session_),catalog_(session_) {}
namespace {
class EphemeralCookies final : public CookieStore {
public:
    std::optional<SavedCookies> load() override { return {}; }
    void save(const SavedCookies&) override {}
    void clear() override {}
};
struct PublicCatalog {
    std::unique_ptr<WebTransport> transport = makeGamerTransport();
    EphemeralCookies storage;
    Session session;
    Catalog catalog{session};
    explicit PublicCatalog(Session::Diagnostic diagnostic) : session(*transport,storage,std::move(diagnostic)) {}
};
}
std::shared_ptr<CatalogRepository> makePublicCatalog(Session::Diagnostic diagnostic) {
    auto owner = std::make_shared<PublicCatalog>(std::move(diagnostic));
    return {owner,&owner->catalog};
}
std::shared_ptr<CatalogRepository> ReadRepositories::publicCatalog() { return makePublicCatalog(); }
}
