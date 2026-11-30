"""Exercise the actual checkout glue with synthetic PlayStation offers; no network or billing."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]


def method(source, name):
    start = source.index('void ApplicationController::' + name + '(')
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


harness = r'''
#include "rental_session_ui_fake.hpp"
#include "core/constants/ui_text.hpp"
#include "features/session/application/stop_retry_budget.hpp"
namespace uiText = fog::constants::ui;
#include "features/session/domain/service_models.hpp"
#include "features/playstation/domain/computer.hpp"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <functional>
#include <iostream>
#include <optional>
#include <memory>
#include <stdexcept>
#include <nlohmann/json.hpp>
#include <variant>
using Json = nlohmann::json;
struct VerifiedOffer { fog::StartRentalRequest request; };
struct ChangedOffer { std::vector<fog::Computer> computers; };
using TaskResult = std::variant<std::monostate,VerifiedOffer,ChangedOffer>;
fog::EntityId identity(int id) { return {fog::ProviderId::Mts,std::to_string(id)}; }
void mutate(fog::Computer& pc,const Json& values) {
    if(values.contains("listed")) pc.listed=values["listed"].get<bool>();
    if(values.contains("launchable")) pc.launchable=values["launchable"].get<bool>();
    if(values.contains("id")) pc.id=identity(values["id"].get<int>());
    if(values.contains("tariff_id")) pc.offerId=values["tariff_id"]==0 ? fog::EntityId{} : identity(values["tariff_id"].get<int>());
    if(values.contains("price")) {
        if(values["price"].is_null()) { pc.hourlyPrice.reset(); pc.price.clear(); }
        else { pc.hourlyPrice=fog::Money{static_cast<int64_t>(values["price"].get<double>()*100),"RUB"}; pc.price=values["price"].dump(); }
    }
}

namespace fog {
std::vector<Computer> currentOffers;
bool failFetch = false;
std::function<void()> duringFetch;
std::vector<Computer> fetchPlayStationComputers() {
    if (duringFetch) duringFetch();
    if (failFetch) throw std::runtime_error("fixture fetch failure");
    return currentOffers;
}
}
constexpr int AppletFocusState_InFocus=1;
int focusState=AppletFocusState_InFocus;
int appletGetFocusState() { return focusState; }
enum class Screen { Details, PlayStationDetails, PlayStation, Consent, Checkout, Recovery, Computers };
enum class Task { VerifyMtsOffer, VerifyPairedOffer };
struct ApplicationController {

    RentalSessionUiFake rentalSession_;
    Screen screen_ = Screen::PlayStationDetails, loginReturn_ = Screen::Details;
    bool selectedPlayStation_=false, ownSteam_=true, exitAfterStop_=false;
    bool vkBlocked=false;
    bool vkPlayBlocksLaunch()const{return vkBlocked;}
    struct Auth { bool signedIn=true; bool authenticated() const { return signedIn; } } auth_;
    struct Catalog {
        auto playStationComputers() { return fog::fetchPlayStationComputers(); }
        std::optional<fog::Computer> computer(const fog::EntityId& id) {
            const auto rows = fog::fetchPlayStationComputers();
            for (const auto& row : rows) if (row.id == id) return row;
            return {};
        }
    } catalogRepository_;
    struct Paired { int calls=0; void create(const fog::StartRentalRequest&) { ++calls; } };
    std::shared_ptr<Paired> paired_=std::make_shared<Paired>();
    struct Provider {
        Auth auth_;
        Catalog catalog_;
        Auth& auth() { return auth_; }
        Catalog& catalog() { return catalog_; }
    };
    std::shared_ptr<Provider> pairedServices_=std::make_shared<Provider>();
    bool ratingFocusLost_=false;
    fog::ProviderId selectedProvider_=fog::ProviderId::Mts;
    fog::ProviderId loginProvider_=fog::ProviderId::Mts;
    struct Checkout {
        int calls=0;
        fog::StartRentalRequest request{};
        void create(const fog::StartRentalRequest& order) { ++calls; request=order; }
    } checkout_;
    struct Recent {
        std::optional<int> value;
        void prepare(std::optional<int> input) { value=input; }
    } recentLaunch_;
    std::vector<fog::Computer> playStationComputers_, computers_;
    std::chrono::steady_clock::time_point playStationLoadedAt_=std::chrono::steady_clock::now();
    std::size_t selection_=0;
    fog::EntityId selectedGameId_=identity(987);
    fog::EntityId selectedComputerId_;
    std::optional<int> selectedRecentGame_=987;
    std::string status_, checkoutStatus_;
    bool storageChecked=false, armed=false;
    int refreshes=0;
    std::function<TaskResult()> worker;
    std::vector<std::string> diagnostics;
    void diagnostic(const std::string& message) { diagnostics.push_back(message); }
    void checkStorage() { storageChecked=true; }
    void armExitHandling() { armed=true; }
    void loadComputers() { screen_ = Screen::Computers; }
    void loadPlayStation() { ++refreshes; screen_=Screen::PlayStation; }
    bool start(Task,std::function<TaskResult()> work) { worker=std::move(work); return true; }
    fog::RentalSessionCoordinator::Admission rentalAdmission() const {return {bool(worker),exitAfterStop_,focusState==AppletFocusState_InFocus};}
    bool startRental(fog::RentalSessionCoordinator::Request request,const char* = "") {
        if(const auto* mts=std::get_if<fog::RentalSessionCoordinator::MtsCreate>(&request)) {
            worker=[this,order=mts->request]() -> TaskResult {checkout_.create(order);return std::monostate{};};return true;
        }
        if(const auto* fh=std::get_if<fog::RentalSessionCoordinator::PairedCreate>(&request)) {
            worker=[this,order=fh->request]() -> TaskResult {paired_->create(order);return std::monostate{};};return true;
        }
        return false;
    }
    bool hasJournal=false, disarmed=false;
    int finishRequests=0;

    void disarmExitHandling() { disarmed=true; armed=false; }
    void beginFinish(const char*) { ++finishRequests; }
    void acceptCreateResult(TaskResult data);
    void createSession();
    void createPairedSession(const fog::Computer&);
    void acceptPairedResult(TaskResult data);
};
'''
harness += method((root/'src/features/session/presentation/rental_controller.cpp').read_text(), 'createSession')
harness += method((root/'src/features/session/presentation/rental_controller.cpp').read_text(), 'createPairedSession')
poll_source = (root/'src/app/application.cpp').read_text()
for target,kind in [('acceptCreateResult','VerifyMtsOffer'),('acceptPairedResult','VerifyPairedOffer')]:
    harness += '\nvoid ApplicationController::'+target+'(TaskResult data) { const auto kind=Task::'+kind+'; using Rental=fog::RentalSessionCoordinator; worker={}; rentalSession_.snapshot.durablePending=hasJournal; rentalSession_.snapshot.pending=hasJournal||rentalSession_.snapshot.launchReserved;\n'
    for marker in ['VerifiedOffer','ChangedOffer']:
        marker_start=poll_source.index('    if ((kind == Task::VerifyMtsOffer || kind == Task::VerifyPairedOffer) && std::holds_alternative<'+marker+'>(data)) {')
        marker_brace=poll_source.index('{',marker_start)
        marker_depth,marker_end=1,marker_brace+1
        while marker_depth:
            marker_depth+=(poll_source[marker_end]=='{')-(poll_source[marker_end]=='}');marker_end+=1
        harness+=poll_source[marker_start:marker_end]+'\n'
    harness+='}\n'



harness += r'''
fog::Computer offer(int id=11573) {
    fog::Computer pc;pc.id=identity(id);pc.name=id==13025?"F4BX8":"3A7X47";
    pc.listed=pc.launchable=true;pc.offerId=identity(57229);pc.hourlyPrice=fog::Money{4900,"RUB"};pc.price="49.0";
    return pc;
}
ApplicationController fixture(int id=11573) {
    ApplicationController app;
    app.playStationComputers_.push_back(offer(id));
    fog::currentOffers=app.playStationComputers_;
    fog::failFetch=false; fog::duringFetch={}; focusState=AppletFocusState_InFocus;
    return app;
}
ApplicationController foghubFixture() {
    auto app=fixture();
    app.rentalSession_.snapshot.pairedSupported=true;
    app.computers_ = app.playStationComputers_;
    app.selectedProvider_=fog::ProviderId::FogHub;
    app.selectedGameId_={fog::ProviderId::FogHub,"95"};
    app.screen_=Screen::Details;
    auto& pc=app.computers_.front();
    pc.id={fog::ProviderId::FogHub,"1838"}; pc.name="f4bX8"; pc.offerId={}; pc.availability=fog::Availability::Online;
    fog::currentOffers=app.computers_;
    return app;
}
int main() {
    {
        auto app=fixture();app.vkBlocked=true;app.createSession();
        assert(!app.worker&&!app.armed&&!app.rentalSession_.state().pending);
        auto paired=foghubFixture();paired.vkBlocked=true;paired.createPairedSession(paired.computers_.front());
        assert(!paired.worker&&!paired.armed&&!paired.rentalSession_.state().pending);
    }
    {
        auto app=foghubFixture(); app.playStationLoadedAt_={}; app.createSession();
        assert(app.armed && app.worker && app.rentalSession_.state().pending && !app.selectedPlayStation_);
        const auto verified=app.worker(); app.worker={};
        assert(std::holds_alternative<VerifiedOffer>(verified) && app.paired_->calls==0 && app.checkout_.calls==0);
        const auto order = std::get<VerifiedOffer>(verified).request;
        assert(order.gameId == app.selectedGameId_ && order.computerId == app.computers_.front().id);
        assert(order.expectedHourlyPrice && order.expectedHourlyPrice->minorUnits == 4900);
        app.acceptPairedResult(verified);
        assert(app.worker && app.rentalSession_.state().pending && app.rentalSession_.state().launchReserved);
        app.worker();
        assert(app.paired_->calls==1 && app.checkout_.calls==0);
        assert(app.diagnostics.size()==1 && app.diagnostics.front()=="Paired checkout request: provider=FH action=create");
    }
    for(int cancellation=0;cancellation<3;++cancellation) {
        auto app=foghubFixture(); app.createSession(); const auto verified=app.worker(); app.worker={};
        if(cancellation==0) app.rentalSession_.request();
        if(cancellation==1) focusState=0;
        if(cancellation==2) app.exitAfterStop_=true;
        app.acceptPairedResult(verified);
        assert(!app.worker && !app.rentalSession_.state().pending && app.disarmed && !app.rentalSession_.requested());
        assert(app.paired_->calls==0 && app.checkout_.calls==0);
    }
    for(int mutation=0;mutation<4;++mutation) {
        auto app=foghubFixture(); app.createSession();
        if(mutation==0) fog::currentOffers.front().availability=fog::Availability::Busy;
        if(mutation==1) fog::currentOffers.front().hourlyPrice->currency="USD";
        if(mutation==2) fog::currentOffers.front().hourlyPrice->minorUnits=5500;
        if(mutation==3) fog::currentOffers.clear();
        const auto changed=app.worker(); app.worker={};
        assert(std::holds_alternative<ChangedOffer>(changed)); app.acceptPairedResult(changed);
        assert(app.disarmed && !app.rentalSession_.state().pending && app.paired_->calls==0 && app.checkout_.calls==0);
    }
    {
        auto app=foghubFixture(); app.pairedServices_->auth_.signedIn=false; app.createSession();
        assert(app.screen_==Screen::Consent && app.loginProvider_==fog::ProviderId::FogHub && !app.worker);
        assert(!app.armed && !app.rentalSession_.state().pending && app.checkout_.calls==0);
    }
    for(int invalid=0;invalid<3;++invalid) {
        auto app=foghubFixture();
        if(invalid==0) app.computers_.front().hourlyPrice.reset();
        if(invalid==1) app.computers_.front().availability=fog::Availability::Busy;
        if(invalid==2) app.computers_.front().launchable=false;
        app.createSession(); assert(!app.worker && !app.armed && app.checkout_.calls==0 && app.paired_->calls==0);
    }
    for (const int id : {11573,13025,7705,5632,5510}) {
        auto app=fixture(id); app.createSession();
        assert(app.armed && app.storageChecked && app.rentalSession_.state().pending && app.worker);
        assert(app.screen_==Screen::Checkout && app.selectedPlayStation_);
        assert(app.selectedComputerId_==identity(id));
        const auto result=app.worker();
        assert(std::holds_alternative<VerifiedOffer>(result) && app.checkout_.calls==0);
        app.acceptCreateResult(result);
        assert(app.worker && app.rentalSession_.state().pending && app.armed && !app.disarmed);
        assert(std::holds_alternative<std::monostate>(app.worker()) && app.checkout_.calls==1);
        assert(app.checkout_.request.computerId==identity(id) && app.checkout_.request.offerId==identity(57229));
        assert(app.checkout_.request.gameId.empty() && !app.checkout_.request.ownAccount);
        assert(!app.recentLaunch_.value);
    }
    for (int cancellation=0; cancellation<3; ++cancellation) {
        auto app=fixture(); app.createSession();
        fog::duringFetch=[&app,cancellation] {
            if (cancellation==0) app.rentalSession_.request(); // Back queued while fetching.
            if (cancellation==1) focusState=0; // HOME before the result is accepted.
            if (cancellation==2) app.exitAfterStop_=true;
        };
        const auto result=app.worker();
        assert(std::holds_alternative<VerifiedOffer>(result) && app.checkout_.calls==0);
        app.worker={};
        app.acceptCreateResult(result);
        assert(!app.worker && app.checkout_.calls==0 && !app.rentalSession_.state().pending && app.disarmed);
        assert(app.screen_==Screen::PlayStation && !app.rentalSession_.requested());
    }
    {
        auto app=fixture(); app.createSession();
        const auto result=app.worker(); app.worker={}; app.hasJournal=true;
        app.acceptCreateResult(result);
        assert(!app.worker && app.checkout_.calls==0 && app.rentalSession_.state().pending && app.finishRequests==1 && !app.disarmed);
    }
    for (const auto& mutation : {Json{{"listed",false}},Json{{"launchable",false}},
                                Json{{"id",42}},Json{{"tariff_id",0}}}) {
        auto app=fixture(); mutate(app.playStationComputers_[0],mutation); app.createSession();
        assert(!app.worker && !app.armed && !app.rentalSession_.state().pending && app.checkout_.calls==0);
    }
    for (const bool missingTimestamp : {false,true}) {
        auto app=fixture();
        app.playStationLoadedAt_=missingTimestamp ? std::chrono::steady_clock::time_point{} :
            std::chrono::steady_clock::now()-std::chrono::seconds(61);
        app.createSession();
        assert(app.refreshes==1 && !app.worker && !app.armed && app.checkout_.calls==0);
        assert(app.screen_==Screen::PlayStation);
    }
    for (const auto& mutation : {Json{{"listed",false}},Json{{"launchable",false}},
                                Json{{"tariff_id",57230}},Json{{"price",50.0}},Json{{"price",nullptr}}}) {
        auto app=fixture(); app.createSession();
        mutate(fog::currentOffers[0],mutation);
        const auto result=app.worker();
        assert(std::holds_alternative<ChangedOffer>(result) && app.checkout_.calls==0);
        assert(std::get<ChangedOffer>(result).computers.size()==fog::currentOffers.size());
    }
    {
        auto app=fixture(); app.createSession(); fog::currentOffers.clear();
        assert(std::holds_alternative<ChangedOffer>(app.worker()) && app.checkout_.calls==0);
    }
    {
        auto app=fixture(); app.createSession(); fog::failFetch=true;
        bool failed=false; try { app.worker(); } catch (const std::runtime_error&) { failed=true; }
        assert(failed && app.checkout_.calls==0); fog::failFetch=false;
    }
    {
        auto app=fixture(); app.auth_.signedIn=false; app.createSession();
        assert(app.screen_==Screen::Consent && app.loginReturn_==Screen::PlayStationDetails);
        assert(!app.worker && !app.armed && !app.rentalSession_.state().pending);
    }
    {
        auto app=fixture(); app.screen_=Screen::Details; app.computers_=app.playStationComputers_;
        app.selectedPlayStation_=true; app.createSession();
        assert(!app.selectedPlayStation_ && app.worker);
        assert(app.selectedComputerId_==identity(11573)); // PS5 identity survives ordinary catalog launch.
        app.worker();
        assert(app.checkout_.calls==1 && app.checkout_.request.gameId==identity(987) && app.checkout_.request.ownAccount);
        assert(app.recentLaunch_.value==987);
    }
    {
        auto app=fixture(); app.rentalSession_.pending(true); app.createSession();
        assert(!app.worker && !app.armed && app.checkout_.calls==0);
    }
    for (const bool stopQueued : {false,true}) {
        auto app=fixture(); app.createSession(); if(stopQueued) app.rentalSession_.request(); else app.rentalSession_.policy.clearRequest();
        mutate(fog::currentOffers[0],Json{{"price",55.0}});
        auto result=app.worker();
        app.acceptCreateResult(std::move(result));
        assert(!app.rentalSession_.state().pending && app.disarmed && !app.armed && !app.rentalSession_.requested());
        assert(app.screen_==Screen::PlayStation && app.playStationComputers_[0].hourlyPrice->minorUnits==5500);
        assert(app.checkout_.calls==0 && app.finishRequests==0);
        assert(app.playStationLoadedAt_!=std::chrono::steady_clock::time_point{});
    }
    {
        auto app=fixture(); app.createSession(); app.hasJournal=true;
        mutate(fog::currentOffers[0],Json{{"price",55.0}});
        app.acceptCreateResult(app.worker());
        assert(app.rentalSession_.state().pending && app.finishRequests==1 && !app.disarmed);
        assert(app.playStationComputers_[0].hourlyPrice->minorUnits==4900 && app.checkout_.calls==0);
    }
    std::cout << "MTS/FH checkout routing: ordinary FH PC, credentials route, fresh offer dispatch, Back/HOME/exit during fetch, tariff/price changes, stale/missing list, absent/invalid PC, fetch failure, auth, journal guard and normal-mode isolation PASS (actual glue; no paid requests)\n";
}
'''
with tempfile.TemporaryDirectory(prefix='fog-playstation-checkout-') as directory:
    path = Path(directory)
    (path/'test.cpp').write_text(harness)
    subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror','-pthread',
                    '-I'+str(root/'src'),'-I'+str(root/'tests'),'-I'+str(root/'third_party'),
                    str(path/'test.cpp'),'-o',str(path/'test')],check=True)
    subprocess.run([str(path/'test')],check=True,timeout=15)

