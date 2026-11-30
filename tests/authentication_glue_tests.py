"""Actual auth coordinator methods with synthetic keyboard/repositories; no network."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
application = (root / 'src/app/application.cpp').read_text()
authentication = (root / 'src/features/auth/presentation/authentication_controller.cpp').read_text()
rental = (root / 'src/features/session/presentation/rental_controller.cpp').read_text()
header = (root / 'src/app/application_controller.hpp').read_text()
navigation = (root / 'src/app/navigation_controller.cpp').read_text()
vk_controller = (root / 'src/features/vkplay/presentation/vk_play_controller.cpp').read_text()


def method(source, name):
    start = source.index('ApplicationController::' + name + '(')
    start = source.rfind('\n', 0, start) + 1
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def enum(name):
    start = header.index('enum class ' + name + ' {')
    return header[start:header.index(';', start) + 1]


harness = r'''
#include "rental_session_ui_fake.hpp"
#include "features/account/domain/account_repository.hpp"
#include "features/session/application/session.hpp"
#include "features/session/application/checkout.hpp"
#include "features/playstation/domain/computer.hpp"
#include "features/session/application/stop_retry_budget.hpp"
#include "core/constants/ui_text.hpp"
#include "core/diagnostics/thread_observation.hpp"
#include "features/session/presentation/session_rating.hpp"
#include "features/session/presentation/session_rating_text.hpp"
#include <algorithm>
#include <cassert>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <variant>
namespace uiText = fog::constants::ui;
std::vector<std::string> logs;
void diagnostic(const std::string& value) {logs.push_back(value);}
std::vector<std::optional<std::string>> answers;
std::size_t keyboardCalls=0;
int failKeyboard=-1;
std::optional<std::string> keyboard(const char* title,const char*,std::size_t limit,bool secret=false) {
    const auto call=keyboardCalls++;
    if(static_cast<int>(call)==failKeyboard) throw std::runtime_error("software keyboard failed (0x123)");
    if(call==0) assert(std::string(title)=="FogHub: login" || std::string(title)=="Phone number +7...");
    if(call==1) assert(std::string(title)=="FogHub: password" && secret && limit==256);
    if(call>=2) assert(std::string(title)=="FogHub: Telegram / VK code" && secret && limit==12);
    return answers.at(call);
}
using u64 = unsigned long long;
constexpr u64 HidNpadButton_A=1,HidNpadButton_B=2,HidNpadButton_X=4,HidNpadButton_R=8;
void SDL_DestroyTexture(void*) {}
constexpr int AppletFocusState_InFocus=1;
int appletGetFocusState() {return AppletFocusState_InFocus;}
namespace fogplay {
''' + enum('Screen') + '\n' + enum('Task') + r'''
struct FakeAuth {
    fog::LoginMethod method=fog::LoginMethod::Credentials;
    fog::AuthStep response=fog::AuthStep::Success;
    bool signedIn=false, failValidation=false, failBegin=false;
    bool saved=false;
    int begins=0, otpAttempts=0, restores=0, forgets=0;
    void forget() {++forgets; signedIn=false; saved=false;}
    fog::RestoreAuthResult restore() {++restores; signedIn=saved; return {saved};}
    fog::LoginRequest received;
    fog::AuthCapabilities capabilities() const {return {method};}
    bool authenticated() const {return signedIn;}
    std::string storageError() const {return {};}
    void validateLogin(const fog::LoginRequest&) {
        if(failValidation) throw std::runtime_error("synthetic invalid credentials");
    }
    fog::AuthResult begin(const fog::LoginRequest& request) {
        ++begins;received=request;
        if(failBegin) throw std::runtime_error("synthetic authentication failure");
        signedIn=response==fog::AuthStep::Success;
        fog::AuthResult result;result.step=response;return result;
    }
    fog::AuthResult answer(const fog::AuthAnswer& challenge) {
        assert(challenge.step == fog::AuthStep::Otp);
        ++otpAttempts;
        if (challenge.value != "123456") throw std::runtime_error("invalid code");
        signedIn = true;
        fog::AuthResult result;result.step=fog::AuthStep::Success;return result;
    }
};
struct FakeAccount {
    bool fail=false;
    int profileCalls=0;
    fog::UserProfile profile() {
        ++profileCalls;
        if(fail) throw std::runtime_error("synthetic profile failure");
        fog::UserProfile result;result.displayName="synthetic account";return result;
    }
};
struct FakeService {
    FakeAuth& authentication;
    FakeAccount& accounts;
    FakeAuth& auth() {return authentication;}
    FakeAccount& account() {return accounts;}
};
struct RestoredProviders {
    bool mts=false,foghub=false,mtsFailed=false,foghubFailed=false;
    std::optional<fog::UserProfile> mtsProfile,foghubProfile;
};
struct RecoveryResult {bool matched=false;};
using FakeOrder=fog::StartRentalRequest;
struct VerifiedOffer {FakeOrder request;};
struct ChangedOffer {std::vector<fog::Computer> computers;};
using TaskResult=std::variant<std::monostate,RestoredProviders,fog::AuthResult,fog::UserProfile,
    fog::GameDetail,fog::Page<fog::Computer>,std::vector<fog::HistoryEntry>,std::vector<fog::Rental>,
    fog::FinishResult,RecoveryResult,VerifiedOffer,ChangedOffer,
    std::optional<fog::SessionRatingForm>,fog::SessionRatingResult,fog::RentalSessionCoordinator::WorkerResult>;
struct FakePaired {void create(const FakeOrder&) {} void bindAuthenticatedAccount() {} void stop() {}};
struct FakeCheckout {fog::CheckoutResult result() {return {};} void create(const FakeOrder&) {}};
struct ApplicationController {
    fog::rating::Presentation rating_;
    FakeAuth auth_;
    FakeAccount account_;
    FakeAuth fhAuth_;
    FakeAccount fhAccount_;
    FakeService mtsService_{auth_,account_}, fhService_{fhAuth_,fhAccount_};
    FakeService* providerServices(fog::ProviderId provider) {
        return provider==fog::ProviderId::FogHub ? &fhService_ : &mtsService_;
    }
    FakeAuth& loginAuth() {return providerServices(loginProvider_)->auth();}
    FakeAccount& loginAccount() {return providerServices(loginProvider_)->account();}
    fog::ProviderId loginProvider_=fog::ProviderId::FogHub, selectedProvider_=fog::ProviderId::FogHub;
    Screen screen_=Screen::Profile,loginReturn_=Screen::Profile;
    FakeService& activeServices() {return *providerServices(selectedProvider_);}
    RestoredProviders restoreProviders(fog::RentalSessionCoordinator::AuthScope, fog::ProviderId);
    Screen credentialRetryScreen() const {return loginReturn_==Screen::Profile?Screen::Profile:Screen::Consent;}
    fog::AuthStep authStep_=fog::AuthStep::Unknown;
    std::future<TaskResult> pending_;
    Task task_=Task::RestoreAuth;
    std::string status_,checkoutStatus_;
    std::size_t selection_=1;
    bool exitAfterStop_=false,stopTaskRunning_=false,sidebar_=false; RentalSessionUiFake rentalSession_;


    bool checkoutAutoPoll_=false,selectedPlayStation_=false,authSaveFailed_=false;
    std::chrono::steady_clock::time_point retryAt_{},checkoutAt_{},playStationLoadedAt_{};
    std::optional<fog::UserProfile> mtsProfile_,foghubProfile_;
    std::vector<fog::Computer> playStationComputers_,computers_;
    std::vector<fog::Rental> sessions_;
    std::vector<fog::HistoryEntry> history_;
    fog::Game detail_;fog::AutomaticComputers autoComputers_;
    struct Catalog {std::vector<int> items() {return {1};} std::size_t selected() const {return 0;}} catalog_;
    struct Ui {std::string controllerHints(const std::string& value) {return value;}} ui_;
    FakeCheckout checkout_;
    std::unique_ptr<FakePaired> paired_=std::make_unique<FakePaired>();
    void* captcha_=nullptr;
    int gameLoads=0;
    int recoveryCalls=0;
    void loadGames() {++gameLoads;}
    void syncPending() {} void disarmExitHandling() {} void armExitHandling() {}
    void pauseSessionRecovery();
    void beginFinish(const char* ="") {} void logCheckoutResult(Task) {} void handleCheckout() {}
    void handlePairedCheckout() {} void recoverSession() {++recoveryCalls;} void loadHistory() {} void loadPlayStation() {} void loadSessions() {} void loadComputers() {}
    void completeSessionRatingLoad(std::optional<fog::SessionRatingForm>) {}
    void completeSessionRatingSubmit(const fog::SessionRatingResult&) {}
    void setCaptcha(const fog::AuthResult&) {}
    void openProfile();void inputProfile(u64);void retrySessionRecovery() {}
    void openSessionRating() {}
    void clearPrivateProviderData(fog::ProviderId);
    void clearExpiredProviderData();
    void saveProviderProfile(fog::ProviderId, fog::UserProfile);
    void cancelSignIn();
    void refreshProfile();void beginLogin();void enterCode();bool start(Task,std::function<TaskResult()>);void poll();
    bool vkPlayScreen() const;
    fog::RentalSessionCoordinator::Admission rentalAdmission() const {return {pending_.valid(),exitAfterStop_,true};}
    void applyRentalEffects(const fog::RentalSessionCoordinator::Effects& effects) {
        if(effects.flow==fog::RentalSessionCoordinator::Flow::Paused) pauseSessionRecovery();
    }
    bool startRental(fog::RentalSessionCoordinator::Request,const char* = "") {return false;}
    void startProviderRestore() {}
    void frame() {
        try {poll();}
        catch(const std::exception& error) {status_=error.what();}
    }
    void drain() {while(pending_.valid()) {pending_.wait();frame();}}
};
}
namespace fog {
}
namespace fogplay {
''' + '\n'.join([method(application, 'openProfile'), method(navigation, 'inputProfile'),
                  method(application, 'refreshProfile'), method(application, 'restoreProviders'), method(application, 'start'),
                  method(application, 'clearPrivateProviderData'), method(application, 'clearExpiredProviderData'),
                  method(application, 'saveProviderProfile'), method(authentication, 'cancelSignIn'),
                  method(rental, 'pauseSessionRecovery'), method(application, 'poll'),
                  method(authentication, 'beginLogin'), method(authentication, 'enterCode'),
                  method(vk_controller, 'vkPlayScreen')]) + r'''
}
void reset(std::vector<std::optional<std::string>> values) {
    answers=std::move(values);keyboardCalls=0;failKeyboard=-1;logs.clear();
}
void noSecretsInLogs() {
    for(const auto& line:logs) {
        assert(line.find("identifier-private")==std::string::npos);
        assert(line.find("password-private")==std::string::npos);
    }
}
int main() {
    using fogplay::ApplicationController;using fogplay::Screen;
    {
        using Scope=fog::RentalSessionCoordinator::AuthScope;
        ApplicationController app;
        app.auth_.saved=true;app.fhAuth_.saved=true;
        const auto selectedFh = app.restoreProviders(Scope::All,fog::ProviderId::FogHub);
        assert(selectedFh.foghub && selectedFh.foghubProfile && !selectedFh.mts && app.auth_.restores==0);
        const auto mts = app.restoreProviders(Scope::All,fog::ProviderId::Mts);
        assert(mts.mts && mts.mtsProfile && !mts.foghub && app.fhAuth_.restores==1);

        const auto pairedRecovery = app.restoreProviders(Scope::FogHub,fog::ProviderId::Mts);
        assert(pairedRecovery.foghub && !pairedRecovery.foghubProfile && !pairedRecovery.mts);
        assert(app.auth_.restores==1 && app.fhAuth_.restores==2 && app.fhAccount_.profileCalls==1);
        const auto mtsRecovery = app.restoreProviders(Scope::Mts,fog::ProviderId::FogHub);
        assert(mtsRecovery.mts && !mtsRecovery.mtsProfile && !mtsRecovery.foghub);
        assert(app.auth_.restores==2 && app.fhAuth_.restores==2 && app.account_.profileCalls==1);
    }
    for (const auto protectedPage : {Screen::History, Screen::Sessions}) {
        ApplicationController app;
        app.loginReturn_=protectedPage;app.screen_=Screen::Auth;
        app.cancelSignIn();
        assert(app.screen_==Screen::Games && app.selection_==0);
    }
    {
        ApplicationController app;
        app.loginAuth().signedIn=true;
        app.history_.emplace_back();app.sessions_.emplace_back();
        app.foghubProfile_=fog::UserProfile{{fog::ProviderId::FogHub,"account-B"},"Account B",{}};
        app.saveProviderProfile(fog::ProviderId::FogHub,{{fog::ProviderId::FogHub,"account-A"},"Account A",{}});
        assert(app.history_.empty() && app.sessions_.empty() && app.foghubProfile_->displayName=="Account A");
        app.history_.emplace_back();app.sessions_.emplace_back();
        app.loginAuth().signedIn=false;
        app.clearExpiredProviderData();
        assert(app.history_.empty() && app.sessions_.empty() && !app.foghubProfile_);
    }
    {
        reset({"identifier-private","password-private"});
        ApplicationController app;
        app.selectedProvider_=fog::ProviderId::Mts;
        app.fhAuth_.signedIn=true;
        app.foghubProfile_=fog::UserProfile{{fog::ProviderId::FogHub,"account-B"},"Account B",{}};
        app.rentalSession_.pending(true);app.rentalSession_.paired(true);app.rentalSession_.pause();
        app.openProfile();
        assert(app.loginProvider_==fog::ProviderId::FogHub);
        app.inputProfile(HidNpadButton_X);
        assert(app.screen_==Screen::Consent && app.fhAuth_.forgets==0 && app.rentalSession_.state().pending);
        app.beginLogin();app.drain();
        assert(app.fhAuth_.begins==1 && app.auth_.begins==0 && app.fhAuth_.forgets==0);
        assert(app.selectedProvider_==fog::ProviderId::Mts && app.screen_==Screen::Recovery && app.rentalSession_.state().pairedPending);
        assert(app.rentalSession_.attempts()==0 && app.foghubProfile_->displayName=="synthetic account");
    }
    for(const bool fail:{false,true}) {
        ApplicationController app;app.screen_=Screen::VkPlay;
        app.start(fogplay::Task::RestoreAuth,[fail]() -> fogplay::TaskResult {
            if(fail)throw std::runtime_error("synthetic MTS restore failure");
            return fogplay::RestoredProviders{};
        });
        app.drain();assert(app.screen_==Screen::VkPlay&&app.gameLoads==0&&!app.pending_.valid());
    }
    {
        ApplicationController app; app.rentalSession_.pending(true);
        app.start(fogplay::Task::RentalOperation,[]() -> fogplay::TaskResult {throw std::runtime_error("synthetic active-list outage");});
        app.drain();
        assert(app.rentalSession_.state().pending && app.rentalSession_.paused() && !app.checkoutAutoPoll_ && app.screen_==Screen::Recovery);
        assert(!app.pending_.valid());
    }
    for (const bool paused : {false,true}) {
        ApplicationController app; app.rentalSession_.pending(true); app.rentalSession_.paired(true); if(paused) app.rentalSession_.pause();
        app.start(fogplay::Task::Profile,[]() -> fogplay::TaskResult {return fog::UserProfile{};}); app.drain();
        assert(app.recoveryCalls==(paused?0:1) && !app.pending_.valid());
        assert(app.rentalSession_.attempts()==0); // profile never dispatches an unbudgeted PairedStop
        if(paused) assert(app.rentalSession_.paused() && app.screen_==Screen::Recovery);
    }
    {
        reset({"identifier-private","password-private"});ApplicationController app;
        app.refreshProfile();
        assert(keyboardCalls==2 && app.screen_==Screen::Auth && app.pending_.valid());
        app.drain();
        assert(app.screen_==Screen::Profile && app.foghubProfile_ && app.loginAuth().begins==1);
        assert(app.loginAuth().received.identifier=="identifier-private" && app.loginAuth().received.secret=="password-private");
        assert(app.status_==uiText::Profile::AuthSaved);noSecretsInLogs();
    }
    for(int field=0;field<2;++field) for(int empty=0;empty<2;++empty) {
        reset({"identifier-private","password-private"});answers[field]=empty?std::optional<std::string>(""):std::nullopt;
        ApplicationController app;app.screen_=Screen::Consent;app.status_="stale status";app.beginLogin();
        assert(app.screen_==Screen::Profile && !app.status_.empty() && app.status_!="stale status" && !app.pending_.valid());
        assert(keyboardCalls==static_cast<std::size_t>(field+1) && app.loginAuth().begins==0);
        assert(logs.back().find(field?"field=password":"field=login")!=std::string::npos);
        assert(logs.back().find(empty?"reason=empty":"reason=not_confirmed")!=std::string::npos);
        assert(app.status_.find("identifier-private")==std::string::npos && app.status_.find("password-private")==std::string::npos);
        assert(app.status_.find("A")!=std::string::npos);noSecretsInLogs();
    }
    for(int field=0;field<2;++field) {
        reset({"identifier-private","password-private"});failKeyboard=field;ApplicationController app;
        app.screen_=Screen::Consent;
        try {app.beginLogin();assert(false);} catch(const std::exception& error) {app.status_=error.what();}
        assert(app.screen_==Screen::Profile && !app.pending_.valid() && !app.status_.empty());noSecretsInLogs();
    }
    for(int failure=0;failure<3;++failure) {
        reset({"identifier-private","password-private"});ApplicationController app;
        app.loginAuth().failValidation=failure==0;app.loginAuth().failBegin=failure==1;app.loginAccount().fail=failure==2;
        try {app.refreshProfile();app.drain();} catch(const std::exception& error) {app.status_=error.what();}
        assert(app.screen_==Screen::Profile && !app.status_.empty() && !app.pending_.valid());noSecretsInLogs();
        app.loginAuth().failValidation=false;app.loginAuth().failBegin=false;app.loginAccount().fail=false;
        // A in Profile refreshes an authenticated profile after profile-load failure;
        // otherwise it starts the credential keyboard again.
        reset({"identifier-private","password-private"});app.refreshProfile();app.drain();
        assert(app.screen_==Screen::Profile && app.foghubProfile_);
        assert(keyboardCalls==(failure==2?0U:2U));noSecretsInLogs();
    }
    {
        reset({"identifier-private","password-private","000000","123456"});
        ApplicationController app;
        app.screen_=Screen::Consent; app.loginReturn_=Screen::Details;
        app.loginAuth().response=fog::AuthStep::Otp;
        app.beginLogin();app.drain();
        assert(app.authStep_==fog::AuthStep::Otp && app.screen_==Screen::Auth);
        app.enterCode();app.drain();
        assert(app.loginAuth().otpAttempts==1 && app.authStep_==fog::AuthStep::Otp && app.screen_==Screen::Auth);
        app.enterCode();app.drain();
        assert(app.loginAuth().otpAttempts==2 && app.screen_==Screen::Details && app.foghubProfile_);
        assert(app.loginAuth().begins==1 && !app.rentalSession_.state().pending);
        noSecretsInLogs();
    }
    for(auto response:{fog::AuthStep::Unknown,fog::AuthStep::Restart}) {
        reset({"identifier-private","password-private"});ApplicationController app;app.loginAuth().response=response;
        app.refreshProfile();app.drain();assert(app.screen_==Screen::Profile && !app.status_.empty());
        app.loginAuth().response=fog::AuthStep::Success;reset({"identifier-private","password-private"});
        app.refreshProfile();app.drain();assert(app.foghubProfile_);
    }
    {
        reset({"+71234567890"});ApplicationController app;app.loginProvider_=fog::ProviderId::Mts;
        app.loginAuth().method=fog::LoginMethod::PhoneCode;
        app.refreshProfile();assert(app.screen_==Screen::Consent && keyboardCalls==0 && !app.pending_.valid());
        app.beginLogin();assert(keyboardCalls==1);app.drain();
        assert(app.screen_==Screen::Profile && app.mtsProfile_ && app.loginAuth().received.secret.empty());
    }
    {
        reset({std::nullopt});ApplicationController app;app.loginAuth().method=fog::LoginMethod::PhoneCode;
        app.rentalSession_.pending(true);app.beginLogin();assert(app.screen_==Screen::Recovery && !app.pending_.valid());
    }
    std::cout<<"Auth actual coordinator: scoped restore, protected page cancellation, private data invalidation, recovery account switch, direct FH login and 2FA retry from rental details, login/password non-confirmed and empty input with visible retry status, keyboard/validation/request/profile failure, retry, unsupported response and MTS consent/phone route PASS\n";
}
'''
with tempfile.TemporaryDirectory(prefix='fog-auth-glue-') as directory:
    path = Path(directory)
    (path / 'test.cpp').write_text(harness)
    subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-I' + str(root / 'src'), '-I' + str(root / 'tests'), str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True, timeout=15)
