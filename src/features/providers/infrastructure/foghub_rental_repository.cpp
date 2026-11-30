#include "features/providers/infrastructure/foghub_rental_repository.hpp"
#include "features/providers/infrastructure/foghub_review_html.hpp"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <nlohmann/json.hpp>

namespace fog::foghub {
namespace {
[[noreturn]] void fail(RepositoryErrorKind kind,const char* message) { throw RepositoryError(kind,message); }
bool sameAuth(const AuthData& a,const AuthData& b) {
    return a.account == b.account && a.generation == b.generation && a.state == b.state;
}
void requireAvailableBalance(const std::optional<Money>& balance) {
    if (!balance || balance->currency != "RUB")
        fail(RepositoryErrorKind::Unavailable,"FogHub balance is unavailable; refresh profile before starting a paid session");
    if (balance->minorUnits <= 0)
        fail(RepositoryErrorKind::Unavailable,"FogHub balance must be positive to start a paid session");
}
bool numeric(const std::string& value) {
    return !value.empty() && value.size() <= 20 && value.front() != '0' &&
        std::all_of(value.begin(),value.end(),[](unsigned char c){ return c >= '0' && c <= '9'; });
}
std::string localLocation(const std::string& location) {
    const std::string origin = "https://foghub.ru";
    if (location.rfind(origin+"/",0) == 0) return location.substr(origin.size());
    return location;
}
PairedEndpoint endpoint(const MoonlightEndpoint& source) {
    // moonlight_url specifies the base HTTP port only. The production pairing
    // client must discover HTTPS through GameStream serverinfo before using it;
    // zero explicitly represents an unspecified HTTPS port, never a fallback.
    return {source.host,0,source.port};
}
using Json = nlohmann::json;
constexpr auto playPath = "/gamer/pc/play";
constexpr auto sessionViewPath = "/gamer/session/view?id=";
constexpr auto reviewPath = "/gamer/session/review";

bool successful(const Json& response) {
    return response.is_object() && response.contains("result") && response["result"] == "success";
}
const Json& field(const Json& object,const char* name) {
    if (const auto found = object.find(name); found != object.end()) return *found;
    fail(RepositoryErrorKind::InvalidResponse,"FogHub API response is missing a required field");
}
const Json& successfulField(const Json& response,const char* name) {
    if (!successful(response)) fail(RepositoryErrorKind::InvalidResponse,"FogHub API operation was not confirmed");
    return field(response,name);
}
std::optional<std::uint64_t> positiveInteger(const Json& value) {
    if (value.is_number_unsigned() && value.get<std::uint64_t>() != 0)
        return value.get<std::uint64_t>();
    if (value.is_number_integer() && !value.is_number_unsigned() && value.get<std::int64_t>() > 0)
        return static_cast<std::uint64_t>(value.get<std::int64_t>());
    return std::nullopt;
}
std::uint64_t apiId(const Json& object,const char* name) {
    if (const auto id = positiveInteger(field(object,name))) return *id;
    fail(RepositoryErrorKind::InvalidResponse,"FogHub API identifier is invalid");
}
std::uint64_t apiId(const EntityId& id) {
    std::uint64_t result = 0;
    const auto* end = id.value.data()+id.value.size();
    const auto parsed = std::from_chars(id.value.data(),end,result);
    if (parsed.ec == std::errc{} && parsed.ptr == end && result != 0) return result;
    fail(RepositoryErrorKind::InvalidRequest,"FogHub identifier is out of range");
}
EntityId apiEntity(const Json& object,const char* name) {
    return {ProviderId::FogHub,std::to_string(apiId(object,name))};
}
std::string nullableText(const Json& row,const char* name) {
    const auto& value = field(row,name);
    if (value.is_null()) return {};
    if (value.is_string()) return value.get<std::string>();
    fail(RepositoryErrorKind::InvalidResponse,"FogHub API text field is invalid");
}
std::optional<Json> gamerSession(Session& session,const RentalId& id) {
    try {
        const auto response = session.gamerApi(sessionViewPath+id.value);
        const auto& row = successfulField(response,"session");
        if (apiEntity(row,"id") != id)
            fail(RepositoryErrorKind::InvalidResponse,"FogHub API returned a different session");
        return std::optional<Json>(std::in_place,row);
    } catch (const GamerApiError& error) {
        if (error.status() == 404) return std::nullopt;
        throw;
    }
}
std::string dateOrderKey(const std::string& date) {
    // FogHub renders calendar dates in day-first order. Normalize to a
    // sortable key and reject placeholders such as an all-zero end date.
    const bool includesSeconds = date.size() == 19;
    if ((!includesSeconds && date.size() != 16) || date[2] != '.' || date[5] != '.' ||
            date[10] != ' ' || date[13] != ':' || (includesSeconds && date[16] != ':'))
        fail(RepositoryErrorKind::InvalidResponse,"FogHub API session date is invalid");
    const auto year = date.substr(6,4);
    const auto month = date.substr(3,2);
    const auto day = date.substr(0,2);
    const auto hour = date.substr(11,2);
    const auto minute = date.substr(14,2);
    const auto second = includesSeconds ? date.substr(17,2) : "00";
    const auto ordered = year+month+day+hour+minute+second;
    if (!std::all_of(ordered.begin(),ordered.end(),[](char digit){ return digit >= '0' && digit <= '9'; }) ||
            year == "0000" || month < "01" || month > "12" || day < "01" || day > "31" ||
            hour > "23" || minute > "59" || second > "59")
        fail(RepositoryErrorKind::InvalidResponse,"FogHub API session date is invalid");
    return ordered;
}
RentalInspectionState gamerSessionState(const Json& session) {
    const auto status = positiveInteger(field(session,"status"));
    const auto end = nullableText(session,"date_end");
    if (status == 1 && end.empty()) return RentalInspectionState::Preparing;
    if (status == 2 && !end.empty()) {
        (void)dateOrderKey(end);
        return RentalInspectionState::Terminal;
    }
    return RentalInspectionState::Unknown;
}
std::string gamerPcName(const Json& row) {
    auto name = nullableText(row,"pc_name");
    if (name.size() > 1024 || std::any_of(name.begin(),name.end(),[](unsigned char c){ return c < 32 || c == 127; }))
        fail(RepositoryErrorKind::InvalidResponse,"FogHub API computer name is invalid");
    return name;
}
struct GamerPlayQuote {
    std::uint64_t game;
    std::uint64_t price;
    PairedEndpoint endpoint;
};
std::string gamerPlayQuery(std::uint64_t pc,std::optional<std::uint64_t> game) {
    std::string path = std::string(playPath)+"?id="+std::to_string(pc)+"&resume=0";
    if (game) path += "&gameId="+std::to_string(*game);
    return path;
}
GamerPlayQuote gamerPlayQuote(const Json& response,std::uint64_t pc,std::optional<std::uint64_t> requestedGame) {
    if (apiId(successfulField(response,"pc"),"id") != pc)
        fail(RepositoryErrorKind::InvalidResponse,"FogHub API returned a different computer");
    const auto game = apiId(response,"game_id");
    if (requestedGame && *requestedGame != game)
        fail(RepositoryErrorKind::InvalidResponse,"FogHub API returned a different game");
    if (field(response,"requires_pin") != true || field(response,"insecure") != false)
        fail(RepositoryErrorKind::Unavailable,"FogHub did not offer a fresh secured Moonlight pairing");
    const auto price = positiveInteger(field(response,"price"));
    if (!price || !positiveInteger(field(response,"balance")))
        fail(RepositoryErrorKind::Unavailable,"FogHub price or balance is unavailable");
    return {game,*price,endpoint(parseMoonlightEndpoint(nullableText(response,"url_moonlight")))};
}
bool hasGamerReview(const Json& row) {
    const auto& value = field(row,"has_review");
    if (!value.is_boolean()) fail(RepositoryErrorKind::InvalidResponse,"FogHub API review state is invalid");
    return value.get<bool>();
}
struct GamerReview {
    int rating;
    std::string message;
};
GamerReview gamerReview(Session& session,const RentalId& id,const EntityId& computer) {
    const auto response = session.gamerApi(std::string(reviewPath)+"?id="+id.value);
    const auto& review = successfulField(response,"review");
    // The exact owned session is already verified through session/view.
    // The review schema permits null IDs, but any supplied ID must match.
    const auto& sessionId = field(review,"session_id");
    const auto& computerId = field(review,"pc_id");
    if ((!sessionId.is_null() && apiEntity(review,"session_id") != id) ||
            (!computerId.is_null() && apiEntity(review,"pc_id") != computer))
        fail(RepositoryErrorKind::InvalidResponse,"FogHub API returned a different review");
    const auto rating = apiId(review,"rating");
    if (rating > 5) fail(RepositoryErrorKind::InvalidResponse,"FogHub API review score is invalid");
    return {static_cast<int>(rating),nullableText(review,"message")};
}
bool allowSubmission(const PairedSubmissionCheck& check) {
    try { return check && check(); } catch (...) { return false; }
}
std::atomic<std::uint64_t> handleSequence{0};
}
void Rentals::validateId(const EntityId& id) {
    if (id.provider != ProviderId::FogHub || !numeric(id.value))
        fail(RepositoryErrorKind::InvalidRequest,"Invalid FogHub rental or computer identifier");
}
void Rentals::synchronize() {
    const auto current = session_.auth();
    if (!sameAuth(current,scope_)) {
        pending_.reset(); ratingPending_.reset(); observedComputers_.clear(); pairedEndpoints_.clear();
        unresolvedCreate_ = false; unresolvedRental_.reset(); scope_ = current;
    }
    if (!session_.authenticated() || current.state != AuthState::Authenticated ||
        current.account.provider != ProviderId::FogHub || current.account.empty())
        fail(RepositoryErrorKind::NotAuthenticated,"FogHub sign-in required");
}
std::set<std::string> Rentals::idleBaseline(const Session::OwnHistory& history) {
    std::set<std::string> baseline;
    for (const auto& row : history.rows) {
        if (row.state == HistoryState::Active)
            fail(RepositoryErrorKind::ActiveRentalExists,"FogHub has an active rental");
        if (!terminal(row)) fail(RepositoryErrorKind::OutcomeUnknown,"FogHub has an active or unverified rental");
        baseline.insert(row.id);
    }
    return baseline;
}
const HistoryRow* Rentals::find(const Session::OwnHistory& history,const RentalId& id) {
    const auto match = std::find_if(history.rows.begin(),history.rows.end(),[&](const HistoryRow& row){ return row.id == id.value; });
    return match == history.rows.end() ? nullptr : &*match;
}
bool Rentals::terminal(const HistoryRow& row) {
    return row.state == HistoryState::Finished && !row.finishedAt.empty();
}
RentalInspection Rentals::inspection(const Session::OwnHistory& history,const RentalId& id) {
    if (!sameAuth(history.owner,session_.auth()) || !sameAuth(history.owner,scope_)) return {};
    const auto* row = find(history,id);
    if (!row || !numeric(row->computerId)) return {};
    const EntityId computer{ProviderId::FogHub,row->computerId};
    const auto state = terminal(*row) ? RentalInspectionState::Terminal :
        row->state == HistoryState::Active ? RentalInspectionState::Preparing : RentalInspectionState::Unknown;
    return rememberInspection(id,computer,state);
}
RentalInspection Rentals::rememberInspection(const RentalId& id,const EntityId& computer,
        RentalInspectionState state) {
    const auto known = observedComputers_.find(id.value);
    if (known != observedComputers_.end() && known->second != computer) return {};
    observedComputers_[id.value] = computer;
    RentalInspection result{id,scope_.account,computer,state,std::nullopt};
    // Ownership does not establish a stream endpoint. Continue only on a
    // previously paired endpoint retained for this exact rental and auth scope.
    const auto address = pairedEndpoints_.find(id.value);
    if (state == RentalInspectionState::Preparing && address != pairedEndpoints_.end()) {
        result.state = RentalInspectionState::Ready;
        result.endpoint = address->second;
    }
    return result;
}
void Rentals::clearClosedCreate(const RentalInspection& inspection) {
    if (inspection.state == RentalInspectionState::Terminal && unresolvedRental_ &&
            *unresolvedRental_ == inspection.rental) {
        unresolvedCreate_ = false;
        unresolvedRental_.reset();
        pairedEndpoints_.erase(inspection.rental.value);
    }
}
std::set<std::string> Rentals::gamerIdleBaseline(bool checkBalance) {
    const auto profile = session_.profile();
    if (profile.account != scope_.account || !sameAuth(scope_,session_.auth()))
        fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed");
    if (checkBalance) requireAvailableBalance(profile.balance);
    std::set<std::string> ids;
    for (const auto& row : session_.gamerSessions()) {
        const auto state = gamerSessionState(row);
        if (state == RentalInspectionState::Preparing)
            fail(RepositoryErrorKind::ActiveRentalExists,"FogHub has an active rental");
        if (state != RentalInspectionState::Terminal)
            fail(RepositoryErrorKind::OutcomeUnknown,"FogHub session state is unverified");
        const auto id = apiEntity(row,"id");
        if (!ids.insert(id.value).second)
            fail(RepositoryErrorKind::InvalidResponse,"FogHub API returned a duplicate session");
    }
    return ids;
}
PairedPreparation Rentals::prepareGamerRental(const StartRentalRequest& request,PairedPreparationStage& stage) {
    const auto pc = apiId(request.computerId);
    std::optional<std::uint64_t> game;
    if (!request.gameId.empty()) game = apiId(request.gameId);
    stage = PairedPreparationStage::IdleBaseline;
    auto baseline = gamerIdleBaseline();
    stage = PairedPreparationStage::ConnectionPage;
    const auto response = session_.gamerApi(gamerPlayQuery(pc,game));
    stage = PairedPreparationStage::ConnectionForm;
    const auto quote = gamerPlayQuote(response,pc,game);
    if (request.expectedHourlyPrice && (request.expectedHourlyPrice->currency != "RUB" ||
            request.expectedHourlyPrice->minorUnits <= 0 ||
            quote.price != static_cast<std::uint64_t>(request.expectedHourlyPrice->minorUnits)))
        fail(RepositoryErrorKind::Unavailable,"FogHub hourly price changed");
    stage = PairedPreparationStage::AccountRecheck;
    if (!sameAuth(scope_,session_.auth())) fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed");
    EntityId handle{ProviderId::FogHub,"pair-"+std::to_string(++handleSequence)};
    pending_ = Pending{handle,request.computerId,scope_,{},quote.game,quote.price,quote.endpoint,std::move(baseline),
        std::chrono::steady_clock::now()+std::chrono::seconds(120)};
    return {handle,request.computerId,quote.endpoint,{}};
}
PairedPreparation Rentals::preparePairedRental(const StartRentalRequest& request) {
    auto stage = PairedPreparationStage::Validation;
    try {
        validateId(request.computerId); synchronize();
        if (request.ownAccount || !request.offerId.empty())
            fail(RepositoryErrorKind::Unsupported,"FogHub launch options are unsupported");
        if (!request.gameId.empty()) validateId(request.gameId);
        if (unresolvedCreate_) fail(RepositoryErrorKind::OutcomeUnknown,"FogHub creation outcome requires reconciliation");
        // Replace any old preparation immediately, including when a fresh read fails.
        pending_.reset();
        if (session_.usesGamerApi()) return prepareGamerRental(request,stage);
        stage = PairedPreparationStage::ComputerPreview;
        const auto computer = parseComputerPreview(session_.readPublic("/pc/preview?id="+request.computerId.value),request.computerId.value);
        if (!computer.fhAvailable || computer.pricePerHour.empty())
            fail(RepositoryErrorKind::Unavailable,"FogHub computer is not currently available for paired launch");
        stage = PairedPreparationStage::AccountHistory;
        const auto history = session_.ownHistory();
        requireAvailableBalance(history.balance);
        stage = PairedPreparationStage::IdleBaseline;
        auto baseline = idleBaseline(history);
        stage = PairedPreparationStage::ConnectionPage;
        auto page = session_.readRentalPage("/pc/play?id="+request.computerId.value);
        stage = PairedPreparationStage::FreshPairingLink;
        const auto freshLink = freshPairingLink(page,request.computerId.value);
        if (!freshLink.empty()) {
            stage = PairedPreparationStage::FreshPairingPage;
            page = session_.readRentalPage(freshLink);
        }
        stage = PairedPreparationStage::ConnectionForm;
        auto form = parseConnectForm(page,request.computerId.value);
        if (!freshLink.empty() && form.actionPath != freshLink)
            fail(RepositoryErrorKind::InvalidResponse,"FogHub fresh pairing action changed");
        const auto address = endpoint(form.endpoint);
        stage = PairedPreparationStage::AccountRecheck;
        if (!sameAuth(history.owner,session_.auth())) fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed");
        EntityId handle{ProviderId::FogHub,"pair-"+std::to_string(++handleSequence)};
        pending_ = Pending{handle,request.computerId,history.owner,std::move(form),std::nullopt,0,address,std::move(baseline),
            // Discovery and the fresh account/history preflight consume bounded
            // calls. This is a one-use local lease, not a server CSRF lifetime.
            std::chrono::steady_clock::now()+std::chrono::seconds(120)};
        return {handle,request.computerId,address,{}};
    } catch (const SessionReviewRequired& error) {
        throw PairedPreparationError(stage,error.kind(),error.rental());
    } catch (const RepositoryError& error) {
        throw PairedPreparationError(stage,error.kind());
    } catch (...) {
        throw PairedPreparationError(stage,RepositoryErrorKind::InternalFailure);
    }
}
PairedLaunchReceipt Rentals::createPairedRental(const EntityId& handle,const std::string& pin) {
    return createPairedRental(handle,pin,[] { return true; });
}
PairedLaunchReceipt Rentals::createPairedRental(const EntityId& handle,const std::string& pin,
        const PairedSubmissionCheck& canSubmit) {
    Pending pending;
    Query fields;
    std::optional<Json> body;
    try {
        synchronize();
        if (pin.size() != 4 || !std::all_of(pin.begin(),pin.end(),[](unsigned char c){ return c >= '0' && c <= '9'; }))
            fail(RepositoryErrorKind::InvalidRequest,"Invalid Moonlight pairing PIN");
        if (!pending_ || pending_->handle != handle)
            fail(RepositoryErrorKind::InvalidRequest,"FogHub preparation is missing or already used");
        pending = std::move(*pending_); pending_.reset();
        if (!sameAuth(pending.owner,session_.auth()) || std::chrono::steady_clock::now() >= pending.expires)
            fail(RepositoryErrorKind::InvalidRequest,"FogHub preparation has expired");
        if (unresolvedCreate_) fail(RepositoryErrorKind::OutcomeUnknown,"FogHub creation outcome requires reconciliation");
        std::set<std::string> baseline;
        if (pending.apiGame) {
            baseline = gamerIdleBaseline();
            const auto pc = apiId(pending.computer);
            // Pairing initialization can take time. Read the same offer after
            // pairing starts and ensure price and the pairing target are still current.
            const auto response = session_.gamerApi(gamerPlayQuery(pc,pending.apiGame));
            const auto quote = gamerPlayQuote(response,pc,pending.apiGame);
            if (quote.price != pending.apiPrice || quote.endpoint.host != pending.endpoint.host ||
                    quote.endpoint.httpPort != pending.endpoint.httpPort)
                fail(RepositoryErrorKind::Unavailable,"FogHub pairing offer changed before dispatch");
            body.emplace(Json{{"id",pc},{"gameId",*pending.apiGame},{"resume",false},
                {"pin",pin},{"use_bonus",false},{"insecure",false}});
        } else {
            const auto before = session_.ownHistory();
            requireAvailableBalance(before.balance);
            if (!sameAuth(before.owner,pending.owner)) fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed");
            baseline = idleBaseline(before);
            fields = {{"_csrf",pending.form.csrf},{"moonlight_url",pending.form.moonlightUrl},{"Pc[pin]",pin}};
            if (pending.form.hasBonusChoice) fields.emplace_back("Pc[use_bonus]","0");
        }
        if (!sameAuth(pending.owner,session_.auth()) || baseline != pending.baseline)
            fail(RepositoryErrorKind::OutcomeUnknown,"FogHub history changed before creation");
        if (std::chrono::steady_clock::now() >= pending.expires)
            fail(RepositoryErrorKind::InvalidRequest,"FogHub preparation has expired");
        if (!allowSubmission(canSubmit)) throw PairedSubmissionCancelled();
        if (!sameAuth(pending.owner,session_.auth()))
            fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed");
    } catch (const PairedSubmissionCancelled&) {
        throw;
    } catch (const RepositoryError& error) {
        throw PairedSubmissionNotSubmitted(error.kind());
    } catch (...) {
        throw PairedSubmissionNotSubmitted(RepositoryErrorKind::InternalFailure);
    }
    // The caller persists intent before dispatch. A lost response never permits
    // retrying the paid mutation or adopting a different client's rental.
    unresolvedCreate_ = true;
    RentalId identified{ProviderId::FogHub,{}};
    bool receivedResponse = false;
    try {
        if (pending.apiGame) {
            const auto response = session_.gamerApi(playPath,body);
            receivedResponse = true;
            const auto& rental = field(response,"session");
            const auto candidate = apiEntity(rental,"id");
            if (!sameAuth(pending.owner,session_.auth()) || apiEntity(rental,"pc_id") != pending.computer ||
                    pending.baseline.count(candidate.value))
                fail(RepositoryErrorKind::OutcomeUnknown,"FogHub creation returned an unverified session");
            identified = candidate;
            unresolvedRental_ = identified;
            observedComputers_[identified.value] = pending.computer;
            if (!successful(response) || apiEntity(field(response,"pc"),"id") != pending.computer ||
                    apiId(rental,"game_id") != *pending.apiGame || field(response,"with_resume") != false ||
                    field(rental,"insecure") != false || field(rental,"use_bonus") != false)
                return {identified,true};
            pairedEndpoints_[identified.value] = pending.endpoint;
            return {identified,false};
        }
        const bool freshPair = pending.form.actionPath == "/pc/play?id="+pending.computer.value+"&resume=0";
        const auto submitted = session_.submitPairing(pending.computer.value,fields,freshPair);
        receivedResponse = true;
        const auto expected = "/pc/play-success?id="+pending.computer.value+"&withResume=0";
        if ((submitted.status != 302 && submitted.status != 303) || localLocation(submitted.location) != expected)
            fail(RepositoryErrorKind::OutcomeUnknown,"FogHub creation did not return a verified success route");
        const auto success = parseLaunchSuccess(session_.readRentalPage(expected),pending.computer.value,expected);
        identified.value = success.rentalId;
        // A receipt pointing to a baseline rental is not evidence of this create.
        if (pending.baseline.count(identified.value))
            fail(RepositoryErrorKind::OutcomeUnknown,"FogHub creation returned an existing rental");
        observedComputers_[identified.value] = pending.computer;
        pairedEndpoints_[identified.value] = pending.endpoint;
        unresolvedRental_ = identified;
        // Return the exact receipt before any further network work. The
        // coordinator journals this ID, then inspectRental verifies ownership.
        return {identified,false};
    } catch (const RepositoryError& error) {
        if (!identified.empty() && !pending.baseline.count(identified.value)) return {identified,true};
        if (!receivedResponse && (error.kind() == RepositoryErrorKind::NotSubmitted ||
                error.kind() == RepositoryErrorKind::Unsupported)) {
            unresolvedCreate_ = false;
            throw PairedSubmissionNotSubmitted(error.kind());
        }
        fail(RepositoryErrorKind::OutcomeUnknown,"FogHub creation outcome is unknown; do not retry");
    } catch (...) {
        if (!identified.empty() && !pending.baseline.count(identified.value)) return {identified,true};
        fail(RepositoryErrorKind::OutcomeUnknown,"FogHub creation outcome is unknown; do not retry");
    }
}
RentalInspection Rentals::inspectGamerRental(const RentalId& id) {
    (void)apiId(id);
    const auto row = gamerSession(session_,id);
    if (!row || !sameAuth(scope_,session_.auth())) return {};
    return rememberInspection(id,apiEntity(*row,"pc_id"),gamerSessionState(*row));
}
RentalInspection Rentals::inspectRental(const RentalId& id) {
    validateId(id);
    synchronize();
    const auto read = [&] {
        if (session_.usesGamerApi()) return inspectGamerRental(id);
        return inspection(session_.ownHistory(),id);
    };
    const auto result = read();
    if (result.state == RentalInspectionState::Terminal) {
        const auto second = read();
        if (second.rental != result.rental || second.account != result.account || second.computer != result.computer ||
                second.state != RentalInspectionState::Terminal) return {};
    }
    // Only confirmed terminal evidence unblocks creation.
    clearClosedCreate(result);
    return result;
}
void Rentals::resolveUnknownPairedCreate(const AccountId& account,const std::function<void()>& clearJournal) {
    synchronize();
    const auto owner = scope_;
    if (owner.account != account)
        fail(RepositoryErrorKind::NotAuthenticated,"FogHub account does not match the recorded launch");
    if (!clearJournal)
        fail(RepositoryErrorKind::InvalidRequest,"FogHub recovery requires the rental journal");
    const auto readIdleHistory = [&] {
        if (session_.usesGamerApi()) return gamerIdleBaseline(false);
        const auto history = session_.ownHistory();
        if (!sameAuth(history.owner,owner))
            fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed during recovery");
        return idleBaseline(history);
    };
    const auto first = readIdleHistory();
    const auto second = readIdleHistory();
    if (!sameAuth(session_.auth(),owner))
        fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed during recovery");
    if (first != second || (unresolvedRental_ && !second.count(unresolvedRental_->value)))
        fail(RepositoryErrorKind::OutcomeUnknown,"FogHub history changed during recovery");

    clearJournal();
    unresolvedCreate_ = false;
    unresolvedRental_.reset();
    pending_.reset();
    pairedEndpoints_.clear();
}
std::vector<Rental> Rentals::activeSessions(bool) {
    synchronize();
    std::vector<Rental> result;
    if (session_.usesGamerApi()) {
        for (const auto& row : session_.gamerSessions(true)) {
            if (gamerSessionState(row) != RentalInspectionState::Preparing)
                fail(RepositoryErrorKind::InvalidResponse,"FogHub active sessions contain an unverified state");
            result.push_back({apiEntity(row,"id"),gamerPcName(row),apiEntity(row,"pc_id")});
        }
        if (!sameAuth(scope_,session_.auth())) fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed");
        return result;
    }
    const auto history = session_.ownHistory();
    for (const auto& row : history.rows) {
        if (row.state == HistoryState::Unknown || (row.state == HistoryState::Finished && !terminal(row)))
            fail(RepositoryErrorKind::OutcomeUnknown,"FogHub history has an unverified rental");
        if (row.state == HistoryState::Active) result.push_back({{ProviderId::FogHub,row.id},row.computerName,
            EntityId{ProviderId::FogHub,row.computerId}});
    }
    return result;
}
bool Rentals::finishGamerSession(const RentalId& id,const PairedSubmissionCheck& canSubmit) {
    const auto verified = inspectRental(id);
    const auto owner = scope_;
    if (verified.rental != id || verified.state == RentalInspectionState::Unknown)
        fail(RepositoryErrorKind::OutcomeUnknown,"FogHub rental ownership or state is unverified");
    if (verified.state == RentalInspectionState::Terminal) return true;
    const std::optional<Json> body(std::in_place,Json{{"id",apiId(id)}});
    if (!allowSubmission(canSubmit)) throw PairedSubmissionCancelled();
    if (!sameAuth(owner,session_.auth()))
        fail(RepositoryErrorKind::NotSubmitted,"FogHub account changed before dispatch");
    try {
        const auto response = session_.gamerApi("/gamer/session/close",body);
        const auto& row = successfulField(response,"session");
        return apiEntity(row,"id") == id && apiEntity(row,"pc_id") == verified.computer &&
            gamerSessionState(row) == RentalInspectionState::Terminal;
    } catch (const RepositoryError& error) {
        if (error.kind() == RepositoryErrorKind::NotSubmitted || error.kind() == RepositoryErrorKind::Unsupported) throw;
        fail(RepositoryErrorKind::OutcomeUnknown,"FogHub close outcome is unknown; do not retry");
    }
}
bool Rentals::finishSession(const RentalId& id) {
    return finishSession(id,[] { return true; });
}
bool Rentals::finishSession(const RentalId& id,const PairedSubmissionCheck& canSubmit) {
    validateId(id); synchronize();
    if (session_.usesGamerApi()) return finishGamerSession(id,canSubmit);
    const auto history = session_.ownHistory();
    const auto verified = inspection(history,id);
    if (verified.rental != id || verified.state == RentalInspectionState::Unknown)
        fail(RepositoryErrorKind::OutcomeUnknown,"FogHub rental ownership or state is unverified");
    if (verified.state == RentalInspectionState::Terminal) {
        const auto second = inspection(session_.ownHistory(),id);
        const bool confirmed = second.rental == id && second.account == verified.account && second.computer == verified.computer &&
            second.state == RentalInspectionState::Terminal;
        if (confirmed) clearClosedCreate(second);
        return confirmed;
    }
    const auto page = history.rowPages.find(id.value);
    if (page == history.rowPages.end() || page->second >= history.pages.size())
        fail(RepositoryErrorKind::InvalidResponse,"FogHub close evidence is missing");
    const auto close = parseCloseAction(history.pages[page->second],id.value);
    if (close.method != CloseMethod::Get || close.path != "/session/close?id="+id.value)
        fail(RepositoryErrorKind::InvalidResponse,"Unsupported FogHub close action");
    if (!allowSubmission(canSubmit)) throw PairedSubmissionCancelled();
    try {
        const auto response = session_.closeRental(id.value);
        if ((response.status == 302 || response.status == 303) && localLocation(response.location) == "/session/list") return true;
        if (response.status == 200 && response.contentType.rfind("text/html",0) == 0) return true;
    } catch (const RepositoryError& error) {
        if (error.kind() == RepositoryErrorKind::Unsupported || error.kind() == RepositoryErrorKind::NotSubmitted) throw;
        fail(RepositoryErrorKind::OutcomeUnknown,"FogHub close outcome is unknown; do not retry");
    }
    fail(RepositoryErrorKind::OutcomeUnknown,"FogHub close outcome is unknown; do not retry");
}
CreationReceipt Rentals::createOrder(const StartRentalRequest&) {
    fail(RepositoryErrorKind::Unsupported,"FogHub does not support MTS order creation");
}
RentalPreparation Rentals::orderStatus(const CreationId&) {
    fail(RepositoryErrorKind::Unsupported,"FogHub does not support MTS order status");
}
std::optional<SessionRatingForm> Rentals::gamerRatingForm(const std::optional<RentalId>& requested) {
    std::optional<Json> selected;
    if (requested) {
        (void)apiId(*requested);
        selected = gamerSession(session_,*requested);
        if (!selected || gamerSessionState(*selected) != RentalInspectionState::Terminal)
            fail(RepositoryErrorKind::InvalidRequest,"Only finished FogHub sessions can be rated");
    } else {
        std::string latest;
        bool ambiguous = false;
        for (const auto& row : session_.gamerSessions()) {
            if (gamerSessionState(row) != RentalInspectionState::Terminal || hasGamerReview(row)) continue;
            const auto key = dateOrderKey(nullableText(row,"date_start"));
            if (!selected || key > latest) {
                selected.emplace(row);
                latest = key;
                ambiguous = false;
            } else if (key == latest) {
                ambiguous = true;
            }
        }
        if (ambiguous) fail(RepositoryErrorKind::InvalidResponse,"Latest FogHub review is ambiguous");
    }
    if (!selected) return std::nullopt;

    const auto rental = apiEntity(*selected,"id");
    const auto computer = apiEntity(*selected,"pc_id");
    SessionRatingForm result;
    result.rental = rental;
    result.computerName = gamerPcName(*selected);
    result.sessionDate = nullableText(*selected,"date_start");
    (void)dateOrderKey(result.sessionDate);
    result.alreadyRated = hasGamerReview(*selected);
    if (result.alreadyRated) result.existingScore = gamerReview(session_,rental,computer).rating;
    if (!sameAuth(scope_,session_.auth())) fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed");
    if (result.alreadyRated) return result;

    result.preparation = {ProviderId::FogHub,"review-"+std::to_string(++handleSequence)};
    result.commentSupported = true;
    result.commentMaxLength = 2000;
    ratingPending_ = RatingPending{rental,result.preparation,computer,scope_};
    return result;
}
SessionRatingResult Rentals::submitGamerRating(const SessionRatingRequest& request) {
    const auto pending = *ratingPending_;
    const auto before = gamerSession(session_,request.rental);
    const auto ownedTerminal = [&](const std::optional<Json>& row) {
        return sameAuth(pending.owner,session_.auth()) && row &&
            apiEntity(*row,"pc_id") == pending.computer && gamerSessionState(*row) == RentalInspectionState::Terminal;
    };
    if (!ownedTerminal(before))
        fail(RepositoryErrorKind::InvalidResponse,"FogHub review ownership changed");

    // Never overwrite an existing review or replay an unknown write. Read the
    // exact session and review even when the POST response is lost.
    if (!hasGamerReview(*before)) {
        const std::optional<Json> body(std::in_place,Json{
            {"id",apiId(request.rental)},{"rating",request.score},{"message",request.comment}});
        ratingPending_.reset();
        try { (void)session_.gamerApi(reviewPath,body); } catch (...) {}
    }
    try {
        const auto after = gamerSession(session_,request.rental);
        if (ownedTerminal(after) && hasGamerReview(*after)) {
            const auto verified = gamerReview(session_,request.rental,pending.computer);
            if (sameAuth(pending.owner,session_.auth()) && verified.rating == request.score &&
                    verified.message == request.comment) {
                ratingPending_.reset();
                return {request.rental,request.score};
            }
        }
    } catch (...) {}
    fail(RepositoryErrorKind::OutcomeUnknown,"FogHub rating could not be confirmed");
}
std::optional<SessionRatingForm> Rentals::ratingForm(const std::optional<RentalId>& requested) {
    if (requested) validateId(*requested);
    synchronize(); ratingPending_.reset();
    if (session_.usesGamerApi()) return gamerRatingForm(requested);
    const auto history=session_.ownHistory();
    if (!sameAuth(history.owner,scope_) || !sameAuth(history.owner,session_.auth()))
        fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed");
    const HistoryRow* selected=nullptr;
    std::optional<int> score;
    std::string latest;
    bool ambiguous=false;
    // Parse each bounded history page once, including for a long prior-run history.
    std::map<std::size_t,std::map<std::string,std::optional<int>>> pageRatings;
    for (const auto& row:history.rows) {
        if (requested && row.id!=requested->value) continue;
        if (!terminal(row)) {
            if (requested) fail(RepositoryErrorKind::InvalidRequest,"Only finished sessions can be rated");
            continue;
        }
        const auto page=history.rowPages.find(row.id);
        if (page==history.rowPages.end() || page->second>=history.pages.size())
            fail(RepositoryErrorKind::InvalidResponse,"FogHub review history is incomplete");
        auto ratings=pageRatings.find(page->second);
        if(ratings==pageRatings.end()) ratings=pageRatings.emplace(page->second,sessionHistoryRatings(history.pages[page->second])).first;
        const auto entry=ratings->second.find(row.id);
        if(entry==ratings->second.end()) fail(RepositoryErrorKind::InvalidResponse,"FogHub review row is missing");
        const auto rating=entry->second;
        if (requested) { selected=&row; score=rating; break; }
        if (rating) continue;
        // The verified history date is DD.MM.YYYY HH:mm. Do not assume row or ID order.
        const auto& time=row.startedAt;
        if (time.size()!=16) fail(RepositoryErrorKind::InvalidResponse,"FogHub review date is invalid");
        const auto key=time.substr(6,4)+time.substr(3,2)+time.substr(0,2)+time.substr(11,5);
        if (!selected || key>latest) { selected=&row;latest=key;ambiguous=false; }
        else if(key==latest) ambiguous=true;
    }
    if (ambiguous) fail(RepositoryErrorKind::InvalidResponse,"Latest FogHub review is ambiguous");
    if (!selected) {
        if(requested) fail(RepositoryErrorKind::InvalidRequest,"Finished FogHub session was not found");
        return std::nullopt;
    }
    const RentalId rental{ProviderId::FogHub,selected->id};
    const EntityId computer{ProviderId::FogHub,selected->computerId}; validateId(computer);
    SessionRatingForm result; result.rental=rental;result.computerName=selected->computerName;
    result.sessionDate=selected->startedAt;
    result.alreadyRated=score.has_value();result.existingScore=score;
    if(score) return result;
    (void)parseSessionReviewForm(session_.readRentalPage("/session/review?id="+rental.value),rental.value);
    if(!sameAuth(history.owner,session_.auth())) fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed");
    result.preparation={ProviderId::FogHub,"review-"+std::to_string(++handleSequence)};
    result.commentSupported=true;result.commentMaxLength=2000;
    ratingPending_=RatingPending{rental,result.preparation,computer,history.owner};
    return result;
}
SessionRatingResult Rentals::submitRating(const SessionRatingRequest& request) {
    validateId(request.rental); synchronize();
    if(request.score<1 || request.score>5 || !validSessionReviewMessage(request.comment))
        fail(RepositoryErrorKind::InvalidRequest,"Invalid session rating or comment");
    if(!ratingPending_ || ratingPending_->handle!=request.preparation || ratingPending_->rental!=request.rental ||
        !sameAuth(ratingPending_->owner,session_.auth()))
        fail(RepositoryErrorKind::InvalidRequest,"FogHub review preparation has expired");
    if (session_.usesGamerApi()) return submitGamerRating(request);
    const auto pending=*ratingPending_;
    const auto before=session_.ownHistory();
    const auto* row=find(before,request.rental);
    if(!sameAuth(before.owner,pending.owner) || !row || !terminal(*row) || row->computerId!=pending.computer.value)
        fail(RepositoryErrorKind::InvalidResponse,"FogHub review ownership changed");
    const auto score=sessionHistoryRating(before.pages.at(before.rowPages.at(row->id)),row->id);
    if(score) {
        if(*score!=request.score) fail(RepositoryErrorKind::InvalidRequest,"FogHub session already has a different rating");
        ratingPending_.reset(); return {request.rental,*score};
    }
    // Fetch a fresh CSRF after editing. No form URL/token is exposed to presentation.
    const auto form=parseSessionReviewForm(session_.readRentalPage("/session/review?id="+request.rental.value),request.rental.value);
    if(!sameAuth(pending.owner,session_.auth())) fail(RepositoryErrorKind::NotAuthenticated,"FogHub account changed");
    const Query fields{{"_csrf",form.csrf},{"Review[rating]",std::to_string(request.score)},{"Review[message]",request.comment}};
    // One dispatch per explicit action. HTTP acknowledgement is insufficient;
    // even a lost response can be reconciled by the exact owned history row.
    try { (void)session_.submitSessionRating(request.rental.value,fields); }
    catch (...) { /* Reconcile a possibly accepted request without replaying it. */ }
    try {
        const auto after=session_.ownHistory();
        const auto* confirmed=find(after,request.rental);
        if(sameAuth(after.owner,pending.owner) && confirmed && terminal(*confirmed) && confirmed->computerId==pending.computer.value) {
            const auto rating=sessionHistoryRating(after.pages.at(after.rowPages.at(confirmed->id)),confirmed->id);
            if(rating && *rating==request.score) {ratingPending_.reset();return {request.rental,*rating};}
        }
    } catch (...) { /* Preserve an unknown submission outcome with a fixed error. */ }
    fail(RepositoryErrorKind::OutcomeUnknown,"FogHub rating could not be confirmed");
}
}
