#include "features/providers/infrastructure/foghub_rental_repository.hpp"
#include "features/session/application/paired_checkout.hpp"
#include <cassert>
#include <deque>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>

using namespace fog;
using namespace fog::foghub;
namespace {
std::string fixture(const std::string& name) {
    std::ifstream input("tests/fixtures/foghub/"+name+".html");
    assert(input.good());
    return {std::istreambuf_iterator<char>(input),std::istreambuf_iterator<char>()};
}
std::string replace(std::string value,const std::string& from,const std::string& to) {
    const auto offset = value.find(from); assert(offset != std::string::npos);
    value.replace(offset,from.size(),to); return value;
}
std::string all(std::string value,const std::string& from,const std::string& to) {
    std::size_t offset = 0;
    while ((offset=value.find(from,offset)) != std::string::npos) {
        value.replace(offset,from.size(),to); offset += to.size();
    }
    return value;
}
std::string history(bool active) {
    auto page = all(fixture(active ? "history-active" : "history-terminal"),"9000002","9000042");
    return all(std::move(page),"1836","42");
}
std::string baseline() {
    auto page = history(false);
    const auto start = page.find("<tr data-key=\"9000042\""); assert(start != std::string::npos);
    const auto end = page.find("</tr>",start); assert(end != std::string::npos);
    page.erase(start,end+5-start);
    return replace(std::move(page),"1–2 из 2","1–1 из 1");
}
std::string withRatedPrevious(std::string page) {
    return replace(std::move(page),
        "<a class=\"btn btn-sm btn-warning\" href=\"/session/review?id=9000001\" pjax=\"0\">Оценить</a>",
        "<small><div>Оценка: 5<br>Синтетический отзыв</div></small>");
}
WebResponse html(std::string body) { return {200,std::move(body),{},"text/html; charset=UTF-8"}; }
struct FakeWeb final : WebTransport {
    std::string profile = fixture("account"), currentHistory = baseline();
    std::string connect = fixture("connect-metadata-synthetic");
    std::string afterCreate = history(true), afterClose = history(false);
    std::string defaultHistoryPage2;
    std::deque<std::string> queuedHistory;
    WebResponse submitted{302,{},"/pc/play-success?id=42&withResume=0",{}};
    WebResponse success = html(fixture("launch-success-metadata-synthetic"));
    WebResponse closed{302,{},"/session/list",{}};
    unsigned posts = 0, closes = 0, successReads = 0, historyReads = 0;
    unsigned defaultPage2Reads = 0;
    unsigned failHistoryAt = 0;
    bool loseCreate = false, loseClose = false, failCreatedHistory = false;
    bool unsentCreate = false, unsentClose = false;
    bool failDefaultPage2 = false;
    bool previousClient = false, freshSubmitted = false;
    std::string failPath;
    WebResponse balance{200,"{\"balance\":\"250.00\"}",{},"application/json"};
    bool unexpectedFailure = false;
    TransportFailure readFailure = TransportFailure::Network;
    Query fields;
    std::function<void()> historyReadAction;
    std::function<void(const Query&)> submitAction;
    WebResponse get(const std::string& path) override {
        if (path == failPath) {
            if (unexpectedFailure) throw std::runtime_error("private synthetic response and endpoint");
            throw TransportError(readFailure);
        }
        if (path == "/user/info") return html(profile);
        if (path == "/user/balance") return balance;
        if (path == "/session/list") {
            ++historyReads;
            if (historyReadAction) historyReadAction();
            if (historyReads==failHistoryAt) throw TransportError(readFailure);
            if (failCreatedHistory && posts) throw TransportError(readFailure);
            if (queuedHistory.empty()) return html(currentHistory);
            auto value=queuedHistory.front(); queuedHistory.pop_front(); return html(value);
        }
        if (path == "/session/list?page=2") {
            ++defaultPage2Reads;
            if (failDefaultPage2) throw TransportError(readFailure);
            return html(defaultHistoryPage2);
        }
        if (path == "/pc/preview?id=42") return html(all(fixture("computer-preview-card-excerpt"),"1838","42"));
        if (path == "/pc/play?id=42") {
            if (previousClient) return html("<!doctype html><html><body><form method='post' action='/pc/play?id=42'><button>Продолжить</button></form><a href='/pc/play?id=42&amp;resume=0'>подключите его снова</a></body></html>");
            return html(connect);
        }
        if (path == "/pc/play?id=42&resume=0") {
            assert(previousClient);
            return html(all(connect,"/pc/play?id=42","/pc/play?id=42&amp;resume=0"));
        }
        if (path == "/pc/play-success?id=42&withResume=0") {
            ++successReads; return success;
        }
        assert(false && "Unexpected request; no arbitrary redirect or close GET is allowed");
        return {};
    }
    WebResponse submitLogin(const Query&) override { assert(false); return {}; }
    WebResponse submitPairing(const std::string& pc,const Query& value) override {
        if (submitAction) submitAction(value);
        assert(pc == "42"); ++posts; fields=value; currentHistory=afterCreate;
        if (unsentCreate) throw TransportError(TransportFailure::NotSubmitted);
        if (loseCreate) throw TransportError(TransportFailure::Network);
        return submitted;
    }
    WebResponse submitPairing(const std::string& pc,const Query& value,bool freshPair) override {
        assert(freshPair==previousClient); freshSubmitted=freshPair;
        return submitPairing(pc,value);
    }
    WebResponse closeRental(const std::string& rental) override {
        assert(rental == "9000042"); ++closes;
        if (unsentClose) throw TransportError(TransportFailure::NotSubmitted);
        if (loseClose) throw TransportError(TransportFailure::Network);
        currentHistory=afterClose; return closed;
    }
    std::vector<std::string> cookies() override { return {"synthetic-cookie"}; }
    void restoreCookies(const std::vector<std::string>&) override {}
    void clearCookies() override {}
    void cancel() noexcept override {}
};
struct Store final : CookieStore {
    std::optional<SavedCookies> load() override { return SavedCookies{"login:fixture-user",{"synthetic-cookie"}}; }
    void save(const SavedCookies&) override {}
    void clear() override {}
};
struct Setup {
    FakeWeb web;
    Store store;
    Session session{web,store};
    Rentals rentals{session};
    Setup() { assert(session.restore().restored); }
    PairedPreparation prepare() { return rentals.preparePairedRental({{ProviderId::FogHub,"42"},{},{},false}); }
    PairedLaunchReceipt create() { return rentals.createPairedRental(prepare().id,"0123"); }
};
template<class Action> void rejects(RepositoryErrorKind kind,Action&& action) {
    bool rejected=false;
    try { action(); }
    catch (const RepositoryError& error) {
        rejected=true; assert(error.kind()==kind);
        const std::string message=error.what();
        assert(message.find("synthetic-csrf")==std::string::npos && message.find("192.0.2.42")==std::string::npos &&
            message.find("0123")==std::string::npos);
    }
    assert(rejected);
}
template<class Action> void stagedFailure(PairedPreparationStage stage,RepositoryErrorKind kind,Action&& action) {
    bool rejected=false;
    try { action(); }
    catch (const PairedPreparationError& error) {
        rejected=true;
        assert(error.stage()==stage && error.kind()==kind);
        assert(std::string(error.what())=="Paired rental preparation failed");
    }
    assert(rejected);
}
using Json = nlohmann::json;
struct FakeGamer final : WebTransport {
    unsigned offerReads = 0, sessionLists = 0, launches = 0, closes = 0, reviewWrites = 0;
    std::optional<Json> rental;
    std::optional<Json> review;
    bool loseLaunch = false, loseClose = false, omitSession = false, wrongReceiptGame = false;
    bool loseReview = false, closeRemainsActive = false;
    int quotedPrice = 12000, balance = 25000;
    std::string quotedEndpoint = "192.0.2.42:47989";
    std::function<void()> launchSubmitted, readHistory;
    bool usesGamerApi() const noexcept override { return true; }
    static WebResponse json(const Json& body,long status = 200) {
        return {status,body.dump(),{},"application/json"};
    }
    Json player() const { return {{"id",19},{"login","fixture-user"},{"balance",balance}}; }
    static Json active() {
        return {{"id",9000042},{"pc_id",42},{"game_id",76},{"status",1},
            {"date_start","28.11.2026 12:00:00"},{"date_end",nullptr},{"duration",nullptr},
            {"pc_name","Fixture PC"},{"game_name","Fixture Game"},{"income_gamer",nullptr},
            {"has_review",false},{"insecure",false},{"use_bonus",false}};
    }
    WebResponse gamerRequest(const std::string& path,const std::string* body,const std::string& token) override {
        if (path == "/gamer/user/login") {
            assert(body && token.empty());
            return json({{"result","success"},{"token","fixture-token"},{"token_type","Bearer"},{"user",player()}});
        }
        assert(token == "fixture-token");
        if (path == "/gamer/user/me") return json({{"result","success"},{"user",player()}});
        if (path.rfind("/gamer/session?",0) == 0) {
            assert(!body);
            ++sessionLists;
            if (readHistory) readHistory();
            const bool activeOnly = path.find("status=1") != std::string::npos;
            Json rows = Json::array();
            if (rental && (!activeOnly || (*rental)["status"] == 1)) rows.push_back(*rental);
            return json({{"items",rows},{"_links",Json::object()},{"_meta",{
                {"totalCount",rows.size()},{"pageCount",rows.empty() ? 0 : 1},{"currentPage",1},{"perPage",100}
            }}});
        }
        if (path == "/gamer/pc/play?id=42&resume=0&gameId=76" || path == "/gamer/pc/play?id=42&resume=0") {
            assert(!body);
            ++offerReads;
            return json({{"result","success"},{"pc",{{"id",42}}},{"game_id",76},
                {"requires_pin",true},{"resume",false},{"insecure",false},{"price",quotedPrice},
                {"balance",25000},{"url_moonlight",quotedEndpoint}});
        }
        if (path == "/gamer/pc/play") {
            assert(body);
            const Json expected{{"id",42},{"gameId",76},{"resume",false},{"pin","0123"},{"use_bonus",false},{"insecure",false}};
            assert(Json::parse(*body) == expected);
            if (launchSubmitted) launchSubmitted();
            ++launches;
            rental = active();
            if (loseLaunch) throw TransportError(TransportFailure::Network);
            auto response = *rental;
            if (wrongReceiptGame) response["game_id"] = 77;
            return json({{"result","success"},{"session",response},{"pc",{{"id",42}}},{"with_resume",false}});
        }
        if (path == "/gamer/session/view?id=9000042") {
            assert(!body);
            if (omitSession || !rental) return json({{"name","Not Found"},{"status",404},{"code",0}},404);
            return json({{"result","success"},{"session",*rental}});
        }
        if (path == "/gamer/session/close") {
            const Json expected{{"id",9000042}};
            assert(body && Json::parse(*body) == expected && rental);
            ++closes;
            if (closeRemainsActive) throw TransportError(TransportFailure::Network);
            (*rental)["status"] = 2;
            (*rental)["date_end"] = "28.11.2026 12:10:00";
            if (loseClose) throw TransportError(TransportFailure::Network);
            return json({{"result","success"},{"session",*rental}});
        }
        if (path == "/gamer/session/review") {
            const Json expected{{"id",9000042},{"rating",4},{"message","Something concrete"}};
            assert(body && Json::parse(*body) == expected && rental && (*rental)["status"] == 2);
            ++reviewWrites;
            review = {{"id",37},{"session_id",9000042},{"pc_id",42},{"rating",4},{"message","Something concrete"}};
            (*rental)["has_review"] = true;
            if (loseReview) throw TransportError(TransportFailure::Network);
            return json({{"result","success"},{"review",*review}});
        }
        if (path == "/gamer/session/review?id=9000042") {
            assert(!body && review);
            return json({{"result","success"},{"review",*review}});
        }
        assert(false && "Unexpected Gamer API route");
        return {};
    }
    WebResponse get(const std::string&) override { assert(false); return {}; }
    WebResponse submitLogin(const Query&) override { assert(false); return {}; }
    std::vector<std::string> cookies() override { return {}; }
    void restoreCookies(const std::vector<std::string>&) override {}
    void clearCookies() override {}
    void cancel() noexcept override {}
};
struct GamerSetup {
    FakeGamer web;
    Store store;
    Session session{web,store};
    Rentals rentals{session};
    const RentalId id{ProviderId::FogHub,"9000042"};
    const EntityId computer{ProviderId::FogHub,"42"};
    GamerSetup() {
        const auto result = session.login({"fixture-user","fixture-password"});
        assert(result.step == AuthStep::Success);
        assert(session.auth().account.value == "login:fixture-user");
    }
    PairedPreparation prepare() {
        return rentals.preparePairedRental({computer,{},{ProviderId::FogHub,"76"},false,Money{12000,"RUB"}});
    }
};
void gamerRentalAndReview() {
    GamerSetup s;
    const auto preparation = s.prepare();
    assert(preparation.endpoint.host == "192.0.2.42" && preparation.endpoint.httpPort == 47989 &&
        preparation.endpoint.httpsPort == 0);
    const auto receipt = s.rentals.createPairedRental(preparation.id,"0123",[&] {
        return s.web.offerReads == 2 && s.web.launches == 0;
    });
    assert(receipt.rental == s.id && !receipt.reportedError && s.web.launches == 1);
    const auto active = s.rentals.activeSessions();
    assert(active.size() == 1 && active.front().id == s.id && active.front().computerId == s.computer);
    assert(s.rentals.inspectRental(s.id).state == RentalInspectionState::Ready);
    Rentals reopened(s.session);
    assert(reopened.inspectRental(s.id).state == RentalInspectionState::Preparing);
    rejects(RepositoryErrorKind::Unsupported,[&] { reopened.preparePairedReconnect(s.id); });
    assert(reopened.finishSession(s.id) && s.web.closes == 1);
    assert(s.rentals.inspectRental(s.id).state == RentalInspectionState::Terminal);
    assert(s.rentals.finishSession(s.id) && s.web.closes == 1);
    const auto rating = s.rentals.ratingForm(std::nullopt);
    assert(rating && rating->rental == s.id && rating->commentSupported && rating->commentMaxLength == 2000 &&
        !rating->alreadyRated);
    s.web.loseReview = true;
    const auto result = s.rentals.submitRating({s.id,rating->preparation,4,"Something concrete"});
    assert(result.rental == s.id && result.confirmedScore == 4 && s.web.reviewWrites == 1);
    const auto savedReview = s.rentals.ratingForm(s.id);
    assert(savedReview && savedReview->alreadyRated && savedReview->existingScore == 4 && s.web.reviewWrites == 1);
    (*s.web.review)["pc_id"] = nullptr;
    assert(s.rentals.ratingForm(s.id)->existingScore == 4);
    (*s.web.review)["session_id"] = 9000043;
    rejects(RepositoryErrorKind::InvalidResponse,[&] { s.rentals.ratingForm(s.id); });
    assert(!s.rentals.ratingForm(std::nullopt));
}
void gamerRentalSafety() {
    { GamerSetup s; s.web.quotedPrice = 12001;
      stagedFailure(PairedPreparationStage::ConnectionForm,RepositoryErrorKind::Unavailable,[&] { s.prepare(); });
      assert(s.web.launches == 0); }
    { GamerSetup s;
      const auto preparation = s.prepare();
      s.web.quotedPrice = 12001;
      rejects(RepositoryErrorKind::Unavailable,[&] { s.rentals.createPairedRental(preparation.id,"0123"); });
      assert(s.web.offerReads == 2 && s.web.launches == 0); }
    { GamerSetup s;
      const auto preparation = s.prepare();
      s.web.quotedEndpoint = "192.0.2.42:47990";
      rejects(RepositoryErrorKind::Unavailable,[&] { s.rentals.createPairedRental(preparation.id,"0123"); });
      assert(s.web.offerReads == 2 && s.web.launches == 0); }
    { GamerSetup s;
      s.web.rental = FakeGamer::active();
      (*s.web.rental)["status"] = 2;
      (*s.web.rental)["date_end"] = "00.00.0000 00:00:00";
      rejects(RepositoryErrorKind::InvalidResponse,[&] { s.rentals.inspectRental(s.id); });
      rejects(RepositoryErrorKind::InvalidResponse,[&] { s.rentals.finishSession(s.id); });
      assert(s.web.closes == 0); }
    { GamerSetup s;
      const auto preparation = s.prepare();
      s.web.rental = FakeGamer::active();
      rejects(RepositoryErrorKind::ActiveRentalExists,[&] { s.rentals.createPairedRental(preparation.id,"0123"); });
      assert(s.web.launches == 0); }
    { GamerSetup s; s.web.loseLaunch = true;
      const auto preparation = s.prepare();
      rejects(RepositoryErrorKind::OutcomeUnknown,[&] { s.rentals.createPairedRental(preparation.id,"0123"); });
      rejects(RepositoryErrorKind::OutcomeUnknown,[&] { s.prepare(); });
      assert(s.web.launches == 1 && s.web.closes == 0); }
    { GamerSetup s; s.web.wrongReceiptGame = true;
      const auto receipt = s.rentals.createPairedRental(s.prepare().id,"0123");
      assert(receipt.rental == s.id && receipt.reportedError);
      assert(s.rentals.inspectRental(s.id).state == RentalInspectionState::Preparing);
      s.web.omitSession = true;
      assert(s.rentals.inspectRental(s.id).state == RentalInspectionState::Unknown);
      rejects(RepositoryErrorKind::OutcomeUnknown,[&] { s.rentals.finishSession(s.id); });
      assert(s.web.closes == 0); }
    { GamerSetup s;
      const auto receipt = s.rentals.createPairedRental(s.prepare().id,"0123");
      s.web.loseClose = true;
      rejects(RepositoryErrorKind::OutcomeUnknown,[&] { s.rentals.finishSession(receipt.rental); });
      assert(s.rentals.inspectRental(s.id).state == RentalInspectionState::Terminal);
      assert(s.rentals.finishSession(s.id) && s.web.closes == 1); }
}
void preparationDiagnostics() {
    { Setup s; s.web.currentHistory=fixture("history-rated-synthetic");
      assert(!s.prepare().id.empty() && s.web.posts==0 && s.web.closes==0); }
    { Setup s; s.web.failPath="/pc/preview?id=42";
      stagedFailure(PairedPreparationStage::ComputerPreview,RepositoryErrorKind::NetworkFailure,[&] { s.prepare(); });
      assert(s.web.posts==0 && s.web.closes==0); }
    { Setup s; s.web.failPath="/pc/preview?id=42"; s.web.unexpectedFailure=true;
      stagedFailure(PairedPreparationStage::ComputerPreview,RepositoryErrorKind::InternalFailure,[&] { s.prepare(); }); }
    { Setup s; s.web.failHistoryAt=1;
      stagedFailure(PairedPreparationStage::AccountHistory,RepositoryErrorKind::NetworkFailure,[&] { s.prepare(); }); }
    { Setup s; s.web.currentHistory=history(true);
      stagedFailure(PairedPreparationStage::IdleBaseline,RepositoryErrorKind::ActiveRentalExists,[&] { s.prepare(); });
      assert(s.web.posts==0 && s.web.closes==0 && s.web.successReads==0); }
    { Setup s; s.web.currentHistory=replace(history(true),"<small>Активна","<small>Unverified");
      stagedFailure(PairedPreparationStage::IdleBaseline,RepositoryErrorKind::OutcomeUnknown,[&] { s.prepare(); }); }
    { Setup s; s.web.failPath="/pc/play?id=42";
      stagedFailure(PairedPreparationStage::ConnectionPage,RepositoryErrorKind::NetworkFailure,[&] { s.prepare(); }); }
    { Setup s; s.web.connect="<!doctype html><html><body><form method='post'><input name='_csrf'></form></body></html>";
      stagedFailure(PairedPreparationStage::FreshPairingLink,RepositoryErrorKind::InvalidResponse,[&] { s.prepare(); }); }
    { Setup s; s.web.previousClient=true; s.web.failPath="/pc/play?id=42&resume=0";
      stagedFailure(PairedPreparationStage::FreshPairingPage,RepositoryErrorKind::NetworkFailure,[&] { s.prepare(); }); }
    { Setup s; s.web.connect=replace(s.web.connect,"name=\"Pc[pin]\"","name=\"unknown\"");
      stagedFailure(PairedPreparationStage::ConnectionForm,RepositoryErrorKind::InvalidResponse,[&] { s.prepare(); }); }
}
void unavailableBalanceBlocksPaidCheckout() {
    for (const auto& response : std::vector<WebResponse>{
            {503,{},{},{}},{200,"{\"balance\":\"unknown\"}",{},"application/json"},
            {200,"{\"balance\":\"0.009\"}",{},"application/json"},
            {200,"{\"balance\":\"-0.001\"}",{},"application/json"}}) {
        Setup preparing; preparing.web.balance=response;
        stagedFailure(PairedPreparationStage::AccountHistory,RepositoryErrorKind::Unavailable,[&] { preparing.prepare(); });
        assert(preparing.session.authenticated() && preparing.web.posts==0 && preparing.web.closes==0);
        // Balance failures also block a previously prepared, otherwise valid form.
        Setup submitting; const auto handle=submitting.prepare(); submitting.web.balance=response;
        rejects(RepositoryErrorKind::Unavailable,[&] { submitting.rentals.createPairedRental(handle.id,"0123"); });
        assert(submitting.session.authenticated() && submitting.web.posts==0 && submitting.web.closes==0);
        rejects(RepositoryErrorKind::InvalidRequest,[&] { submitting.rentals.createPairedRental(handle.id,"0123"); });
        submitting.web.balance={200,"{\"balance\":\"1,250.00999\"}",{},"application/json"};
        assert(!submitting.create().rental.empty() && submitting.web.posts==1);
        // Closing an existing billable rental must remain possible without balance.
        submitting.web.balance=response;
        assert(submitting.rentals.finishSession({ProviderId::FogHub,"9000042"}) && submitting.web.closes==1);
    }
    Setup network; network.web.failPath="/user/balance";
    assert(!network.session.profile().balance && network.session.authenticated());
    stagedFailure(PairedPreparationStage::AccountHistory,RepositoryErrorKind::Unavailable,[&] { network.prepare(); });
    assert(network.web.posts==0 && network.web.closes==0 && network.session.authenticated());
}
void happyAndExactIds() {
    Setup s;
    const auto prepared=s.prepare();
    const auto historyBeforeCreate=s.web.historyReads;
    assert(prepared.id.provider==ProviderId::FogHub && prepared.id.value!="42" && prepared.rental.empty());
    assert(prepared.endpoint.host=="192.0.2.42" && prepared.endpoint.httpPort==47989 && prepared.endpoint.httpsPort==0);
    const auto receipt=s.rentals.createPairedRental(prepared.id,"0123");
    assert(receipt.rental==EntityId({ProviderId::FogHub,"9000042"}) && !receipt.reportedError && s.web.posts==1);
    // Exactly the pre-POST safety read; no history request delays journaling ID.
    assert(s.web.historyReads==historyBeforeCreate+1);
    assert(s.web.fields==Query({{"_csrf","synthetic-csrf-placeholder"},{"moonlight_url","192.0.2.42:47989"},{"Pc[pin]","0123"}}));
    auto inspected=s.rentals.inspectRental(receipt.rental);
    assert(inspected.state==RentalInspectionState::Ready && inspected.endpoint && inspected.endpoint->host==prepared.endpoint.host &&
        inspected.account==s.session.auth().account && inspected.computer==prepared.computer);
    assert(s.rentals.activeSessions().size()==1);
    assert(s.rentals.finishSession(receipt.rental) && s.web.closes==1);
    inspected=s.rentals.inspectRental(receipt.rental);
    assert(inspected.state==RentalInspectionState::Terminal && !inspected.endpoint);
    assert(s.rentals.finishSession(receipt.rental) && s.web.closes==1);
    // A verified terminal receipt releases the adapter-local creation guard.
    assert(!s.prepare().id.empty());
    rejects(RepositoryErrorKind::Unsupported,[&]{s.rentals.createOrder({});});
    rejects(RepositoryErrorKind::Unsupported,[&]{s.rentals.orderStatus({});});
    rejects(RepositoryErrorKind::Unsupported,[&]{s.rentals.preparePairedReconnect(receipt.rental);});
}
void preparationGuards() {
    Setup bonus; bonus.web.connect=fixture("connect-bonus-metadata-synthetic");
    assert(!bonus.create().rental.empty() && bonus.web.posts==1 && bonus.web.fields.size()==4 &&
        bonus.web.fields.back()==Query::value_type("Pc[use_bonus]","0"));
    Setup freshBonus; freshBonus.web.connect=fixture("connect-bonus-metadata-synthetic"); freshBonus.web.previousClient=true;
    assert(!freshBonus.create().rental.empty() && freshBonus.web.freshSubmitted &&
        freshBonus.web.fields.back()==Query::value_type("Pc[use_bonus]","0"));
    Setup review; review.web.connect=fixture("connect-review-required-synthetic");
    rejects(RepositoryErrorKind::ReviewRequired,[&] { review.prepare(); });
    assert(review.web.posts==0 && review.web.closes==0 && review.web.successReads==0);
    Setup expiredPair; const auto expired=expiredPair.prepare();
    rejects(RepositoryErrorKind::InvalidRequest,[&] {
        expiredPair.rentals.createPairedRental(expired.id,"0123",[] { return false; });
    });
    assert(expiredPair.web.posts==0 && !expiredPair.prepare().id.empty());
    Setup callbackThrows; const auto throwing=callbackThrows.prepare();
    rejects(RepositoryErrorKind::InvalidRequest,[&] {
        callbackThrows.rentals.createPairedRental(throwing.id,"0123",[]() -> bool { throw std::runtime_error("synthetic failure"); });
    });
    assert(callbackThrows.web.posts==0);
    Setup custom; custom.web.connect=all(custom.web.connect,"192.0.2.42:47989","192.0.2.42:54321");
    const auto customPort=custom.prepare();
    assert(customPort.endpoint.httpPort==54321 && customPort.endpoint.httpsPort==0 && custom.web.posts==0);
    Setup active; active.web.currentHistory=history(true);
    rejects(RepositoryErrorKind::ActiveRentalExists,[&]{active.prepare();}); assert(active.web.posts==0);
    Setup unknown; unknown.web.currentHistory=replace(history(true),"<small>Активна","<small>Unverified");
    rejects(RepositoryErrorKind::OutcomeUnknown,[&]{unknown.prepare();}); assert(unknown.web.posts==0);
    Setup incomplete; incomplete.web.currentHistory=replace(baseline(),"1–1 из 1","1–1 из 2");
    rejects(RepositoryErrorKind::InvalidResponse,[&]{incomplete.prepare();}); assert(incomplete.web.posts==0);
    Setup replaced; const auto first=replaced.prepare(); const auto second=replaced.prepare();
    rejects(RepositoryErrorKind::InvalidRequest,[&]{replaced.rentals.createPairedRental(first.id,"0123");});
    rejects(RepositoryErrorKind::InvalidRequest,[&]{replaced.rentals.createPairedRental(second.id,"12345");});
    assert(replaced.web.posts==0);
    Setup generation; const auto old=generation.prepare(); generation.session.forget(); assert(generation.session.restore().restored);
    rejects(RepositoryErrorKind::InvalidRequest,[&]{generation.rentals.createPairedRental(old.id,"0123");}); assert(generation.web.posts==0);
    Setup account; const auto prepared=account.prepare(); account.web.profile=all(account.web.profile,"fixture-user","different-user");
    rejects(RepositoryErrorKind::NotAuthenticated,[&]{account.rentals.createPairedRental(prepared.id,"0123");});
    assert(account.web.posts==0 && !account.session.authenticated());
    Setup changed; const auto handle=changed.prepare(); changed.web.currentHistory=history(true);
    rejects(RepositoryErrorKind::ActiveRentalExists,[&]{changed.rentals.createPairedRental(handle.id,"0123");}); assert(changed.web.posts==0);
}
void unknownCreateNeverRetries() {
    Setup s; const auto prepared=s.prepare(); s.web.loseCreate=true;
    rejects(RepositoryErrorKind::OutcomeUnknown,[&]{s.rentals.createPairedRental(prepared.id,"0123");});
    rejects(RepositoryErrorKind::InvalidRequest,[&]{s.rentals.createPairedRental(prepared.id,"0123");});
    s.web.currentHistory=baseline();
    rejects(RepositoryErrorKind::OutcomeUnknown,[&]{s.prepare();});
    assert(s.web.posts==1 && s.web.successReads==0);
    for (const auto status : {302L,307L,308L,500L,200L}) {
        Setup redirect;
        redirect.web.submitted={status,{},status==302 ? "https://foreign.invalid/pc/play-success?id=42&withResume=0" : "/pc/play-success?id=42&withResume=0",{}};
        rejects(RepositoryErrorKind::OutcomeUnknown,[&]{redirect.create();});
        assert(redirect.web.posts==1 && redirect.web.successReads==0);
    }
    Setup existing;
    existing.web.success.body=all(existing.web.success.body,"9000042","9000001");
    rejects(RepositoryErrorKind::OutcomeUnknown,[&]{existing.create();});
    assert(existing.web.posts==1 && existing.web.successReads==1);
    Setup changedSuccess;
    changedSuccess.web.success={302,{},"/pc/play-success?id=43&withResume=0",{}};
    rejects(RepositoryErrorKind::OutcomeUnknown,[&]{changedSuccess.create();});
    assert(changedSuccess.web.posts==1 && changedSuccess.web.successReads==1);
}
void partialReceiptAndOwnership() {
    Setup vanished; const auto known=vanished.create();
    assert(vanished.rentals.inspectRental(known.rental).state==RentalInspectionState::Ready);
    vanished.web.currentHistory=baseline();
    assert(vanished.rentals.inspectRental(known.rental).state==RentalInspectionState::Unknown);
    rejects(RepositoryErrorKind::OutcomeUnknown,[&]{vanished.prepare();}); assert(vanished.web.posts==1);
    Setup failed; failed.web.failCreatedHistory=true;
    const auto receipt=failed.create(); assert(!receipt.reportedError && receipt.rental.value=="9000042");
    rejects(RepositoryErrorKind::NetworkFailure,[&]{failed.rentals.inspectRental(receipt.rental);});
    rejects(RepositoryErrorKind::OutcomeUnknown,[&]{failed.prepare();});
    Setup missing; missing.web.afterCreate=baseline();
    const auto missingReceipt=missing.create(); assert(!missingReceipt.reportedError && missingReceipt.rental.value=="9000042");
    assert(missing.rentals.inspectRental(missingReceipt.rental).state==RentalInspectionState::Unknown);
    Setup wrong; wrong.web.afterCreate=all(history(true),"/pc/preview?id=42","/pc/preview?id=43");
    const auto wrongReceipt=wrong.create(); assert(!wrongReceipt.reportedError);
    assert(wrong.rentals.inspectRental(wrongReceipt.rental).state==RentalInspectionState::Unknown);
    rejects(RepositoryErrorKind::OutcomeUnknown,[&]{wrong.rentals.finishSession(wrongReceipt.rental);}); assert(wrong.web.closes==0);
    Setup adopted; adopted.web.currentHistory=history(true);
    assert(adopted.rentals.inspectRental({ProviderId::FogHub,"9000042"}).state==RentalInspectionState::Preparing);
    assert(adopted.rentals.inspectRental({ProviderId::FogHub,"42"}).state==RentalInspectionState::Unknown);
    rejects(RepositoryErrorKind::OutcomeUnknown,[&]{adopted.rentals.finishSession({ProviderId::FogHub,"42"});}); assert(adopted.web.closes==0);
    rejects(RepositoryErrorKind::InvalidRequest,[&]{adopted.rentals.inspectRental({ProviderId::Mts,"9000042"});});
}
void closeFreshnessAndOutcomeEvidence() {
    Setup missing; missing.web.currentHistory=baseline();
    rejects(RepositoryErrorKind::OutcomeUnknown,[&]{missing.rentals.finishSession({ProviderId::FogHub,"9000042"});}); assert(missing.web.closes==0);
    Setup malformed; malformed.web.currentHistory=replace(history(true),"href=\"/session/close","data-method='post' href=\"/session/close");
    rejects(RepositoryErrorKind::InvalidResponse,[&]{malformed.rentals.finishSession({ProviderId::FogHub,"9000042"});}); assert(malformed.web.closes==0);
    Setup lost; lost.web.currentHistory=history(true); lost.web.loseClose=true;
    rejects(RepositoryErrorKind::OutcomeUnknown,[&]{lost.rentals.finishSession({ProviderId::FogHub,"9000042"});});
    lost.web.loseClose=false;
    assert(lost.rentals.finishSession({ProviderId::FogHub,"9000042"}) && lost.web.closes==2);
    lost.web.currentHistory=history(false);
    assert(lost.rentals.finishSession({ProviderId::FogHub,"9000042"}) && lost.web.closes==2);
    Setup unstable; unstable.web.queuedHistory={history(false),history(true)};
    assert(!unstable.rentals.finishSession({ProviderId::FogHub,"9000042"}) && unstable.web.closes==0);
    Setup account; const auto receipt=account.create();
    account.web.profile=all(account.web.profile,"fixture-user","different-user");
    rejects(RepositoryErrorKind::NotAuthenticated,[&]{account.rentals.inspectRental(receipt.rental);});
    rejects(RepositoryErrorKind::NotAuthenticated,[&]{account.rentals.finishSession(receipt.rental);});
    assert(account.web.closes==0);
}
struct CheckoutDisk {
    PairedCheckoutLoad saved;
    bool failWrites = false, failClear = false;
};
struct CheckoutJournal final : PairedCheckoutJournal {
    CheckoutDisk& disk;
    explicit CheckoutJournal(CheckoutDisk& value) : disk(value) {}
    PairedCheckoutLoad load() override { return disk.saved; }
    void write(const PairedCheckoutRecord& record) override {
        if (disk.failWrites) throw JournalError("synthetic storage failure");
        disk.saved = {record,true,false};
    }
    void clear() override {
        if (disk.failClear) throw JournalError("synthetic storage failure");
        disk.saved = {};
    }
};
struct AutoPin final : PairingPinGenerator {
    std::string generate() override { return "0123"; }
};
struct LocalPair final : PairingClient {
    const unsigned& launches;
    CheckoutDisk& disk;
    std::string pin;
    bool dispatched = false, alive = true, completeOk = true;
    unsigned begins = 0, completes = 0;
    LocalPair(const unsigned& count,CheckoutDisk& d) : launches(count),disk(d) {}
    bool begin(const PairedEndpoint& endpoint,const std::string& value) override {
        assert(endpoint.host=="192.0.2.42" && endpoint.httpPort==47989 && endpoint.httpsPort==0);
        ++begins; pin=value; return true;
    }
    bool waitReady() override { dispatched=true; return true; }
    bool submissionReady() const noexcept override { return dispatched && alive; }
    bool complete() override {
        ++completes;
        assert(launches>=1 && disk.saved.record.rental.value=="9000042");
        return completeOk;
    }
    void cancelAndJoin() noexcept override { dispatched=false; }
};
struct CheckoutSetup {
    Setup adapter;
    CheckoutDisk disk;
    AutoPin pins;
    LocalPair pair{adapter.web.posts,disk};
    std::chrono::steady_clock::time_point now{};
    std::unique_ptr<PairedCheckoutGuard> guard;
    CheckoutSetup() {
        reset();
        adapter.web.submitAction = [&](const Query& fields) {
            assert(pair.dispatched && pair.pin=="0123");
            assert(fields.back()==std::make_pair(std::string("Pc[pin]"),pair.pin));
            assert(disk.saved.pending && disk.saved.record.rental.empty());
        };
    }
    void reset() { guard=std::make_unique<PairedCheckoutGuard>(adapter.rentals,pair,pins,
        std::make_unique<CheckoutJournal>(disk),[this] { return now; }); }
    PairedCheckoutResult create() { return guard->create({{ProviderId::FogHub,"42"},{},{},false}); }
};
void gamerPairedCheckout() {
    GamerSetup adapter;
    CheckoutDisk disk;
    AutoPin pins;
    LocalPair pair(adapter.web.launches,disk);
    adapter.web.launchSubmitted = [&] {
        assert(pair.dispatched && pair.pin == "0123");
        assert(disk.saved.pending && disk.saved.record.rental.empty() &&
            disk.saved.record.phase == PairedCheckoutPhase::Intent);
    };
    {
        PairedCheckoutGuard guard(adapter.rentals,pair,pins,std::make_unique<CheckoutJournal>(disk));
        const auto ready = guard.create({adapter.computer,{},{ProviderId::FogHub,"76"},false,Money{12000,"RUB"}});
        assert(ready.state == PairedCheckoutState::Ready && ready.rental == adapter.id && pair.completes == 1);
        adapter.web.closeRemainsActive = true;
        assert(guard.stop().state == PairedCheckoutState::RecoveryRequired &&
            disk.saved.record.stopAttempted && adapter.web.closes == 1);
    }
    Rentals reopened(adapter.session);
    PairedCheckoutGuard recovered(reopened,pair,pins,std::make_unique<CheckoutJournal>(disk));
    assert(recovered.stop().state == PairedCheckoutState::RecoveryRequired && adapter.web.closes == 1);
    (*adapter.web.rental)["status"] = 2;
    (*adapter.web.rental)["date_end"] = "28.11.2026 12:10:00";
    assert(recovered.stop().state == PairedCheckoutState::Terminal && !disk.saved.pending);
    assert(adapter.web.launches == 1 && adapter.web.closes == 1);
}
void gamerUnknownCreateManualRecovery() {
    GamerSetup adapter;
    CheckoutDisk disk;
    AutoPin pins;
    LocalPair pair(adapter.web.launches,disk);
    PairedCheckoutGuard guard(adapter.rentals,pair,pins,std::make_unique<CheckoutJournal>(disk));
    adapter.web.loseLaunch = true;
    const auto result = guard.create({adapter.computer,{},{ProviderId::FogHub,"76"},false,Money{12000,"RUB"}});
    assert(result.state == PairedCheckoutState::RecoveryRequired && guard.canManuallyResolve());
    assert(guard.acknowledgeManualResolution().state == PairedCheckoutState::RecoveryRequired && disk.saved.pending);
    const auto active = *adapter.web.rental;
    (*adapter.web.rental)["status"] = 2;
    (*adapter.web.rental)["date_end"] = "28.11.2026 12:10:00";
    const auto terminal = *adapter.web.rental;
    const auto before = adapter.web.sessionLists;
    adapter.web.readHistory = [&] {
        if (adapter.web.sessionLists == before+2) adapter.web.rental = active;
    };
    assert(guard.acknowledgeManualResolution().state == PairedCheckoutState::RecoveryRequired && disk.saved.pending);
    assert(adapter.web.sessionLists == before+2);
    adapter.web.readHistory = {};
    adapter.web.rental = terminal;

    // Recovery is valid for an empty balance after a billed session.
    adapter.web.balance = 0;
    disk.failClear = true;
    assert(guard.acknowledgeManualResolution().state == PairedCheckoutState::RecoveryRequired && disk.saved.pending);
    rejects(RepositoryErrorKind::OutcomeUnknown,[&] { adapter.prepare(); });
    disk.failClear = false;
    const auto successfulBefore = adapter.web.sessionLists;
    assert(guard.acknowledgeManualResolution().state == PairedCheckoutState::Idle && !guard.unresolved());
    assert(adapter.web.sessionLists == successfulBefore+2 && !disk.saved.pending);
    assert(adapter.web.launches == 1 && adapter.web.closes == 0);
    adapter.web.balance = 25000;
    assert(!adapter.prepare().id.empty());
}
void defaultTwentyHistory(FakeWeb& web) {
    web.currentHistory=fixture("history-default-baseline");
    web.afterCreate=fixture("history-default-page1-active");
    web.afterClose=fixture("history-default-page1-terminal");
    web.defaultHistoryPage2=fixture("history-default-page2");
}
void defaultHistoryTwentyToTwentyOne() {
    CheckoutSetup s;
    defaultTwentyHistory(s.adapter.web);
    assert(s.adapter.session.history().size()==20 && s.adapter.web.defaultPage2Reads==0);
    const auto ready=s.create();
    assert(ready.state==PairedCheckoutState::Ready && ready.rental==RentalId({ProviderId::FogHub,"9000042"}) && ready.endpoint);
    assert(s.adapter.web.posts==1 && s.adapter.web.closes==0 && s.pair.completes==1 && s.disk.saved.pending);
    const auto inspected=s.adapter.rentals.inspectRental(ready.rental);
    assert(inspected.state==RentalInspectionState::Ready && inspected.rental==ready.rental &&
        inspected.account==s.adapter.session.auth().account && inspected.computer==EntityId({ProviderId::FogHub,"42"}));
    assert(s.adapter.session.history().size()==21 && s.adapter.web.defaultPage2Reads>=2 &&
        s.adapter.rentals.activeSessions().size()==1);
    const auto readsBeforeStop=s.adapter.web.defaultPage2Reads;
    assert(s.guard->stop().state==PairedCheckoutState::Terminal && s.adapter.web.closes==1 &&
        s.adapter.web.posts==1 && !s.disk.saved.pending && !s.guard->unresolved());
    assert(s.adapter.web.defaultPage2Reads>readsBeforeStop && s.adapter.session.history().size()==21 &&
        s.adapter.rentals.activeSessions().empty());
    assert(s.adapter.rentals.finishSession(ready.rental) && s.adapter.web.closes==1);
    // Both the persisted coordinator guard and adapter-local create guard clear.
    assert(!s.adapter.prepare().id.empty() && s.adapter.web.posts==1);
}
void defaultHistoryExternalEndRecovery() {
    CheckoutSetup s;
    defaultTwentyHistory(s.adapter.web);
    assert(s.create().state==PairedCheckoutState::Ready && s.disk.saved.record.rental.value=="9000042");
    // Another client ended this exact rental while the app was not running.
    s.adapter.web.currentHistory=s.adapter.web.afterClose;
    s.reset();
    assert(s.guard->unresolved() && s.disk.saved.pending);
    const auto readsBeforeBind=s.adapter.web.defaultPage2Reads;
    assert(s.guard->bindAuthenticatedAccount().state==PairedCheckoutState::Terminal &&
        !s.guard->unresolved() && !s.disk.saved.pending && s.adapter.web.closes==0 && s.adapter.web.posts==1);
    assert(s.adapter.web.defaultPage2Reads>=readsBeforeBind+2);
    assert(s.adapter.rentals.finishSession({ProviderId::FogHub,"9000042"}) && s.adapter.web.closes==0);
    assert(!s.adapter.prepare().id.empty());
}
void defaultHistoryIncompleteEvidenceKeepsGuard() {
    for (const bool networkFailure : {true,false}) {
        CheckoutSetup s;
        defaultTwentyHistory(s.adapter.web);
        // The 20-row preflight succeeds; the newly required second page fails
        // only after the paid create returned an exact receipt.
        s.adapter.web.failDefaultPage2=networkFailure;
        if (!networkFailure) s.adapter.web.defaultHistoryPage2.clear();
        assert(s.create().state==PairedCheckoutState::Preparing && s.adapter.web.posts==1 &&
            s.adapter.web.closes==0 && s.disk.saved.pending && s.guard->unresolved() &&
            !s.disk.saved.record.stopRequested && s.disk.saved.record.rental.value=="9000042");
        assert(s.guard->poll().state==PairedCheckoutState::Preparing);
        assert(s.adapter.web.posts==1 && s.adapter.web.closes==0 && s.disk.saved.pending && s.guard->unresolved());
        s.adapter.web.failDefaultPage2=false;
        s.adapter.web.defaultHistoryPage2=fixture("history-default-page2");
        assert(s.guard->poll().state==PairedCheckoutState::Ready && s.adapter.web.closes==0 &&
            s.adapter.web.posts==1 && s.disk.saved.pending && s.guard->unresolved());
        assert(s.guard->stop().state==PairedCheckoutState::Terminal && s.adapter.web.closes==1 &&
            s.adapter.web.posts==1 && !s.disk.saved.pending && !s.guard->unresolved());
    }
    CheckoutSetup missing;
    defaultTwentyHistory(missing.adapter.web);
    missing.adapter.web.afterCreate=all(missing.adapter.web.afterCreate,"9000042","9000099");
    assert(missing.create().state==PairedCheckoutState::RecoveryRequired &&
        missing.disk.saved.record.rental.value=="9000042" && missing.guard->unresolved());
    assert(missing.create().state==PairedCheckoutState::RecoveryRequired && missing.adapter.web.posts==1 &&
        missing.adapter.web.closes==0 && missing.disk.saved.pending);
    // A different terminal row is not permission to release the exact receipt.
    missing.adapter.web.currentHistory=all(missing.adapter.web.afterClose,"9000042","9000099");
    assert(missing.guard->bindAuthenticatedAccount().state==PairedCheckoutState::RecoveryRequired &&
        missing.guard->unresolved() && missing.disk.saved.pending && missing.adapter.web.closes==0);
    missing.adapter.web.currentHistory=missing.adapter.web.afterClose;
    assert(missing.guard->bindAuthenticatedAccount().state==PairedCheckoutState::Terminal &&
        !missing.guard->unresolved() && !missing.disk.saved.pending && missing.adapter.web.closes==0 &&
        missing.adapter.web.posts==1);
}
void acceptedPostAndReadOutages() {
    for (const auto failure : {TransportFailure::NotSubmitted,TransportFailure::Unsupported}) {
        CheckoutSetup s;
        s.adapter.web.failPath="/pc/play-success?id=42&withResume=0";
        s.adapter.web.readFailure=failure;
        const auto result=s.create();
        assert(result.state==PairedCheckoutState::RecoveryRequired && s.adapter.web.posts==1 &&
            s.adapter.web.closes==0 && s.disk.saved.pending && s.guard->unresolved() &&
            s.disk.saved.record.stopRequested && s.disk.saved.record.rental.empty());
        s.reset();
        assert(s.guard->unresolved() && s.create().state==PairedCheckoutState::RecoveryRequired &&
            s.adapter.web.posts==1 && s.adapter.web.closes==0 && s.disk.saved.pending);
    }
    {
        CheckoutSetup s;
        s.adapter.web.failCreatedHistory=true;
        s.adapter.web.readFailure=TransportFailure::NotSubmitted;
        for (int attempt=0;attempt<2;++attempt) {
            const auto result=attempt ? s.guard->poll() : s.create();
            assert(result.state==PairedCheckoutState::Preparing &&
                result.preparationError==RepositoryErrorKind::NetworkFailure &&
                s.disk.saved.record.rental.value=="9000042" && !s.disk.saved.record.stopRequested &&
                s.adapter.web.posts==1 && s.adapter.web.closes==0 && s.disk.saved.pending);
        }
        s.adapter.web.failCreatedHistory=false;
        assert(s.guard->poll().state==PairedCheckoutState::Ready && s.adapter.web.posts==1 &&
            s.adapter.web.closes==0 && s.disk.saved.pending);
    }
    {
        CheckoutSetup s;
        assert(s.create().state==PairedCheckoutState::Ready);
        s.adapter.web.failCreatedHistory=true;
        s.adapter.web.readFailure=TransportFailure::NotSubmitted;
        for (int attempt=0;attempt<2;++attempt) {
            const auto result=s.guard->inspectForResume();
            assert(result.state==PairedCheckoutState::Preparing && !result.endpoint &&
                result.preparationError==RepositoryErrorKind::NetworkFailure &&
                !s.disk.saved.record.stopRequested && s.adapter.web.closes==0);
        }
        s.adapter.web.failCreatedHistory=false;
        assert(s.guard->inspectForResume().state==PairedCheckoutState::Ready &&
            s.adapter.web.posts==1 && s.adapter.web.closes==0);
    }
    {
        CheckoutSetup s;
        assert(s.create().state==PairedCheckoutState::Ready);
        const auto reads=s.adapter.web.historyReads;
        unsigned failures=2;
        s.adapter.web.failCreatedHistory=true;
        s.adapter.web.readFailure=TransportFailure::NotSubmitted;
        s.adapter.web.historyReadAction=[&] {
            if (--failures==0) s.adapter.web.failCreatedHistory=false;
        };
        const auto recovered=s.guard->poll();
        assert(recovered.state==PairedCheckoutState::Ready && recovered.endpoint &&
            s.adapter.web.historyReads==reads+2 && s.adapter.web.posts==1 &&
            s.adapter.web.closes==0 && s.pair.begins==1 && s.pair.completes==1 &&
            !s.disk.saved.record.stopRequested && s.disk.saved.pending);
    }
    {
        CheckoutSetup s;
        s.adapter.web.failCreatedHistory=true;
        s.adapter.web.readFailure=TransportFailure::NotSubmitted;
        assert(s.create().state==PairedCheckoutState::Preparing);
        s.now+=std::chrono::seconds(91);
        const auto expired=s.guard->poll();
        assert(expired.state==PairedCheckoutState::RecoveryRequired && expired.stopRequested &&
            s.disk.saved.record.stopRequested && s.adapter.web.closes==0);
        s.adapter.web.failCreatedHistory=false;
        assert(s.guard->stop().state==PairedCheckoutState::Terminal && s.adapter.web.closes==1);
    }
    {
        CheckoutSetup s;
        assert(s.create().state==PairedCheckoutState::Ready);
        s.adapter.web.failCreatedHistory=true;
        s.adapter.web.readFailure=TransportFailure::NotSubmitted;
        s.adapter.web.historyReadAction=[&] { s.guard->requestStop(); };
        const auto stopped=s.guard->inspectForResume();
        assert(stopped.state==PairedCheckoutState::RecoveryRequired && stopped.stopRequested &&
            s.disk.saved.record.stopRequested && s.adapter.web.closes==0);
    }
}
void automaticCheckoutEndToEnd() {
    { CheckoutSetup s;
      s.adapter.web.currentHistory=withRatedPrevious(baseline());
      s.adapter.web.afterCreate=withRatedPrevious(history(true));
      s.adapter.web.afterClose=withRatedPrevious(history(false));
      const auto result=s.create();
      assert(result.state==PairedCheckoutState::Ready && result.rental.value=="9000042" &&
          s.adapter.web.posts==1 && s.pair.begins==1 && s.pair.completes==1 && s.adapter.web.closes==0);
      assert(s.guard->stop().state==PairedCheckoutState::Terminal && s.adapter.web.closes==1 &&
          s.adapter.web.posts==1 && !s.disk.saved.pending && !s.guard->unresolved()); }
    { CheckoutSetup s; s.adapter.web.currentHistory=history(true);
      const auto result=s.create();
      assert(result.state==PairedCheckoutState::RecoveryRequired && result.rental.empty() &&
          result.preparationStage==PairedPreparationStage::IdleBaseline &&
          result.preparationError==RepositoryErrorKind::ActiveRentalExists);
      assert(result.message=="В аккаунте есть активная сессия. Проверьте её на сайте сервиса перед новым подключением.");
      assert(s.adapter.web.posts==0 && s.adapter.web.closes==0 && s.pair.begins==0 &&
          !s.disk.saved.pending && !s.guard->unresolved()); }
    { CheckoutSetup s; s.adapter.web.connect=fixture("connect-review-required-synthetic");
      const auto result=s.create();
      assert(result.state==PairedCheckoutState::RecoveryRequired && result.rental.empty() &&
          result.message=="Оцените предыдущую сессию на сайте сервиса и повторите подключение." &&
          result.requiredRating==std::optional<RentalId>(RentalId{ProviderId::FogHub,"9000042"}));
      assert(s.adapter.web.posts==0 && s.adapter.web.closes==0 && s.pair.begins==0 &&
          s.pair.completes==0 && !s.disk.saved.pending && !s.guard->unresolved()); }
    { CheckoutSetup s;
      assert(s.create().state==PairedCheckoutState::Ready);
      // stop() first verifies history, then the adapter independently fetches
      // its close-action evidence. Failure in this second read sent no close.
      s.adapter.web.failHistoryAt=s.adapter.web.historyReads+2;
      assert(s.guard->stop().state==PairedCheckoutState::RecoveryRequired && s.adapter.web.closes==0 &&
          s.disk.saved.record.stopRequested && !s.disk.saved.record.stopAttempted);
      assert(s.guard->stop().state==PairedCheckoutState::Terminal && s.adapter.web.closes==1 &&
          s.adapter.web.posts==1 && !s.disk.saved.pending); }
    { CheckoutSetup s; s.adapter.web.previousClient=true;
      assert(s.create().state==PairedCheckoutState::Ready && s.adapter.web.posts==1 && s.adapter.web.freshSubmitted);
      assert(s.guard->stop().state==PairedCheckoutState::Terminal && s.adapter.web.closes==1); }
    { CheckoutSetup s;
      const auto ready=s.create();
      assert(ready.state==PairedCheckoutState::Ready && ready.rental.value=="9000042" && ready.endpoint);
      assert(s.adapter.web.posts==1 && s.pair.begins==1 && s.pair.completes==1 && s.disk.saved.pending);
      const auto reads=s.adapter.web.historyReads;
      s.guard->requestStop();
      assert(s.guard->poll().state==PairedCheckoutState::Terminal && s.adapter.web.closes==1 &&
          s.adapter.web.posts==1 && !s.disk.saved.pending && s.adapter.web.historyReads>=reads+4); }
    { CheckoutSetup s;
      s.adapter.web.historyReadAction = [&] { if (s.adapter.web.historyReads==2) s.pair.alive=false; };
      assert(s.create().state==PairedCheckoutState::Idle && s.adapter.web.posts==0 &&
          !s.disk.saved.pending && !s.guard->unresolved()); }
    { CheckoutSetup s;
      s.adapter.web.historyReadAction = [&] { if (s.adapter.web.historyReads==2) s.guard->requestStop(); };
      assert(s.create().state==PairedCheckoutState::Idle && s.adapter.web.posts==0 &&
          !s.disk.saved.pending && !s.guard->unresolved()); }
    { CheckoutSetup s; s.pair.completeOk=false;
      assert(s.create().state==PairedCheckoutState::Terminal && s.adapter.web.posts==1 && s.adapter.web.closes==1); }
    { CheckoutSetup s; s.adapter.web.loseCreate=true;
      assert(s.create().state==PairedCheckoutState::RecoveryRequired && s.disk.saved.pending);
      s.guard->poll(); s.guard->stop(); s.reset(); s.create();
      assert(s.adapter.web.posts==1 && s.adapter.web.closes==0); }
    { CheckoutSetup s;
      assert(s.create().state==PairedCheckoutState::Ready);
      s.adapter.session.forget(); s.reset();
      assert(s.adapter.session.restore().restored);
      assert(s.guard->bindAuthenticatedAccount().state==PairedCheckoutState::RecoveryRequired);
      assert(s.guard->stop().state==PairedCheckoutState::Terminal && s.adapter.web.posts==1 &&
          s.adapter.web.closes==1 && s.pair.begins==1); }
    { CheckoutSetup s;
      assert(s.create().state==PairedCheckoutState::Ready);
      s.disk.failWrites=true; s.disk.failClear=true; s.adapter.web.loseClose=true;
      assert(s.guard->stop().state==PairedCheckoutState::RecoveryRequired && s.adapter.web.closes==1 && s.disk.saved.pending);
      s.guard->stop(); s.guard->poll();
      assert(s.adapter.web.closes==1 && s.adapter.web.posts==1 && s.guard->unresolved()); }
    { CheckoutSetup s; s.adapter.web.failHistoryAt=2;
      assert(s.create().state==PairedCheckoutState::Idle && s.adapter.web.posts==0 &&
          !s.disk.saved.pending && !s.guard->unresolved());
      assert(s.create().state==PairedCheckoutState::Ready && s.adapter.web.posts==1); }
    { CheckoutSetup s; s.adapter.web.unsentCreate=true;
      assert(s.create().state==PairedCheckoutState::Idle && s.adapter.web.posts==1 &&
          !s.disk.saved.pending && !s.guard->unresolved());
      s.adapter.web.unsentCreate=false; s.adapter.web.currentHistory=baseline();
      assert(s.create().state==PairedCheckoutState::Ready && s.adapter.web.posts==2); }
    { CheckoutSetup s; assert(s.create().state==PairedCheckoutState::Ready);
      s.adapter.web.unsentClose=true;
      assert(s.guard->stop().state==PairedCheckoutState::RecoveryRequired && s.adapter.web.closes==1 &&
          s.disk.saved.record.stopRequested && !s.disk.saved.record.stopAttempted);
      s.reset(); s.adapter.web.unsentClose=false;
      assert(s.guard->stop().state==PairedCheckoutState::Terminal && s.adapter.web.closes==2); }
    { CheckoutSetup s; assert(s.create().state==PairedCheckoutState::Ready);
      s.adapter.web.loseClose=true;
      assert(s.guard->stop().state==PairedCheckoutState::RecoveryRequired && s.disk.saved.record.stopAttempted);
      s.reset(); assert(s.guard->stop().state==PairedCheckoutState::RecoveryRequired && s.adapter.web.closes==1);
      s.adapter.web.currentHistory=s.adapter.web.afterClose;
      assert(s.guard->stop().state==PairedCheckoutState::Terminal && s.adapter.web.closes==1); }
    { CheckoutSetup s; assert(s.create().state==PairedCheckoutState::Ready);
      s.disk.failWrites=true; s.adapter.web.unsentClose=true;
      assert(s.guard->stop().state==PairedCheckoutState::RecoveryRequired && s.adapter.web.closes==1);
      s.disk.failWrites=false; s.adapter.web.unsentClose=false;
      assert(s.guard->stop().state==PairedCheckoutState::Terminal && s.adapter.web.closes==2); }
}
}
int main() {
    gamerRentalAndReview(); gamerRentalSafety(); gamerPairedCheckout(); gamerUnknownCreateManualRecovery();
    happyAndExactIds(); preparationDiagnostics(); unavailableBalanceBlocksPaidCheckout(); preparationGuards(); unknownCreateNeverRetries(); partialReceiptAndOwnership(); closeFreshnessAndOutcomeEvidence(); acceptedPostAndReadOutages(); automaticCheckoutEndToEnd();
    defaultHistoryTwentyToTwentyOne(); defaultHistoryExternalEndRecovery(); defaultHistoryIncompleteEvidenceKeepsGuard();
    std::cout << "FogHub paired rental adapter offline tests passed\n";
}
