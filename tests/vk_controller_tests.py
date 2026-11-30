"""Host behavioral checks of the actual VK controller methods with an isolated API."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'src/features/vkplay/presentation/vk_play_controller.cpp').read_text()
header = (root / 'src/app/application_controller.hpp').read_text()


def body(text, begin, brace):
    depth, end = 1, brace + 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[begin:end]


def method(name):
    at = source.index('ApplicationController::' + name + '(')
    begin = source.rfind('\n', 0, at) + 1
    return body(source, begin, source.index('{', at))


def inline_method(name):
    at = header.index(' ' + name + '(')
    begin = header.rfind('\n', 0, at) + 1
    return body(header, begin, header.index('{', at)).replace(name + '(', 'ApplicationController::' + name + '(', 1)


harness = r'''
#include "features/vkplay/domain/models.hpp"
#include "core/domain/identity.hpp"
#include "core/diagnostics/thread_observation.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
using namespace std::chrono_literals;
namespace fog::vkplay {
enum class AuthStage {None,Init,Verify,Exchange,Save,Refresh};
class ApiError : public std::runtime_error {
public:
    ApiError(const char* value, long status = 0, int curlCode = 0, AuthStage stage = AuthStage::None, long osError = 0) : std::runtime_error(value), status_(status), curlCode_(curlCode), stage_(stage), osError_(osError) {}
    long status()const{return status_;}
    long diagnosticStatus()const{return status_;}
    int curlCode()const{return curlCode_;}
    long osError()const{return osError_;}
    AuthStage stage()const{return stage_;}
    int reason()const{return 0;}
private:
    long status_;
    int curlCode_;
    AuthStage stage_;
    long osError_;
};
class Api {
public:
    SessionState state;
    Game detail;
    Page page;
    QueueState queued{QueueStatus::Waiting,"denied",{},8,237,0};
    std::atomic<unsigned> completes{0},enqueues{0},launches{0},stops{0},logins{0},verifies{0},refreshes{0},restores{0},catalogs{0},queues{0},forgets{0};
    std::function<void()> enqueueAction, stopAction, completeAction, queueAction, verifyAction, restoreAction;
    std::string requestedSearch;
    int requestedPage = 0, requestedPageSize = 0;
    bool cancelled = false;
    SessionState snapshot()const{return state;}
    bool restore(){++restores;if(restoreAction)restoreAction();return state.authenticated;}
    LoginChallenge beginLogin(){++logins;return {"12345678","poll-secret","https://cloud.vkplay.ru/tv?code=12345678",std::numeric_limits<std::int64_t>::max()};}
    bool pollLogin(const LoginChallenge&){++verifies;if(verifyAction)verifyAction();state.authenticated=true;state.userId="same-user";return true;}
    void refresh(){++refreshes;}
    Page games(const std::string& search,int number,int size){++catalogs;requestedSearch=search;requestedPage=number;requestedPageSize=size;auto result=page;result.page=number;result.pageSize=size;return result;}
    Game game(int){return detail;}
    QueueState enqueue(int launcher,const std::string& name){++enqueues;state.pending=PendingLaunch{launcher,"same-user",name,LaunchPhase::Queued};if(enqueueAction)enqueueAction();return queued;}
    QueueState queue(){++queues;if(queueAction)queueAction();return queued;}
    LaunchResult launch(int launcher,const std::string&){++launches;state.pending->phase=LaunchPhase::Running;return {"playkey://private",launcher};}
    void stopPending(){++stops;if(stopAction)stopAction();state.pending.reset();}
    void completeStopped(const PendingLaunch& expected){++completes;if(completeAction)completeAction();assert(state.pending&&state.pending->launcherId==expected.launcherId&&state.pending->userId==expected.userId&&state.pending->phase==expected.phase);state.pending.reset();state.storageFailed=false;}
    void forget(){state.authenticated=false;}
    void forgetPending(){++forgets;state.pending.reset();state.storageFailed=false;}
    void cancel(){cancelled=true;}
};
}
#include "features/vkplay/presentation/vk_play_state.hpp"
using fogplay::VkOperation;
using fogplay::VkResult;
using fogplay::VkPlayState;
using u64 = unsigned long long;
constexpr u64 HidNpadButton_A=1,HidNpadButton_B=2,HidNpadButton_X=4,HidNpadButton_Y=8;
constexpr u64 HidNpadButton_Left=16,HidNpadButton_Right=32,HidNpadButton_Up=64,HidNpadButton_Down=128;
constexpr u64 HidNpadButton_StickLLeft=256,HidNpadButton_StickLRight=512,HidNpadButton_StickLUp=1024,HidNpadButton_StickLDown=2048;
constexpr u64 HidNpadButton_L=4096,HidNpadButton_R=8192;
constexpr int AppletFocusState_InFocus=1;
int focusState=AppletFocusState_InFocus;
int appletGetFocusState(){return focusState;}
std::optional<std::string> keyboardAnswer;
std::optional<std::string> keyboard(const char*,const std::string&,int){return keyboardAnswer;}
std::int64_t vkNowMs(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();}
enum class Screen{VkPlay,VkPlayDetail,VkPlayAuth,VkPlayQueue,VkPlayRecovery,VkPlayLogout,Streaming,Games,Consent,Auth};
struct ApplicationController {
    std::unique_ptr<VkPlayState> vkPlay_=std::make_unique<VkPlayState>();
    Screen screen_=Screen::VkPlay;
    bool sidebar_=false,exitAfterStop_=false,shutdownDone_=false;
    int nav_=0;
    std::string status_,selectedGameName_;
    unsigned arms=0,disarms=0,streamStarts=0,streamCloses=0;
    bool deferTeardown=false;
    struct Rental {
        struct State{bool pending=false;} value;
        const State& state()const{return value;}
    } rentalSession_;
    struct Player {
        struct Snapshot{bool ownsRental=false,teardown=false;fog::ProviderId provider=fog::ProviderId::Mts;} value;
        unsigned cancellations=0;
        Snapshot snapshot()const{return value;}
        void cancel(){++cancellations;}
    } player_;
    std::future<int> pending_;
    struct Latency{void cancel(){}} latency_;
    std::shared_ptr<fog::vkplay::Api> api;
    ApplicationController(){
        focusState=AppletFocusState_InFocus;
        api=std::make_shared<fog::vkplay::Api>();vkPlay_->api=api;
        vkPlay_->initialized=vkPlay_->catalogLoaded=true;
        vkPlay_->session.authenticated=api->state.authenticated=true;
        vkPlay_->session.userId=api->state.userId="same-user";
        vkPlay_->session.accessExpiresAtMs=api->state.accessExpiresAtMs=std::numeric_limits<std::int64_t>::max();
        vkPlay_->refreshAt=std::chrono::steady_clock::now()+1h;
        vkPlay_->game.id=229;vkPlay_->game.name="Steam";
        vkPlay_->game.launchers.push_back({237,"Steam","steam",false});
        api->detail=vkPlay_->game;api->page.items={vkPlay_->game};api->page.count=1;
    }
    ~ApplicationController(){if(vkPlay_->work.valid())vkPlay_->work.wait();}
    void armExitHandling(){++arms;}
    std::vector<std::string> diagnostics;
    void diagnostic(const std::string& value){diagnostics.push_back(value);}
    void disarmExitHandling(){++disarms;}
    void closeStream(){++streamCloses;player_.value.ownsRental=false;player_.value.teardown=deferTeardown;}
    void startStream(const fog::EntityId&,bool){++streamStarts;player_.value={true,false,fog::ProviderId::VkPlay};screen_=Screen::Streaming;}
    bool vkPlayScreen()const;
    bool vkPlayPending()const;
    bool vkPlayOwnsStream()const;
    bool vkPlayBlocksLaunch()const;
    bool vkPlayPreventsExit()const;
    void startVkWork(VkOperation,std::function<void(fog::vkplay::Api&,VkResult&)>);
    void openVkPlay();
    void loadVkCatalog(int page=1);
    void loginVkPlay();
    void launchVkPlay();
    void stopVkPlay();
    void pollVkPlay();
    void inputVkPlay(u64);
    void shutdownVkPlay()noexcept;
    void joined(){assert(vkPlay_->work.valid());vkPlay_->work.wait();pollVkPlay();}
    void pending(){
        auto marker=fog::vkplay::PendingLaunch{237,"same-user","Steam",fog::vkplay::LaunchPhase::Queued};
        vkPlay_->session.pending=api->state.pending=marker;
    }
};
'''
for name in ('vkPlayPending', 'vkPlayOwnsStream', 'vkPlayBlocksLaunch', 'vkPlayPreventsExit'):
    harness += '\n' + inline_method(name)
for name in ('vkPlayScreen', 'startVkWork', 'openVkPlay', 'loadVkCatalog', 'loginVkPlay',
             'launchVkPlay', 'stopVkPlay', 'pollVkPlay', 'inputVkPlay', 'shutdownVkPlay'):
    harness += '\n' + method(name)
harness += r'''
int main(){
    {
        ApplicationController app;app.pending();
        app.api->state.pending->phase=app.vkPlay_->session.pending->phase=fog::vkplay::LaunchPhase::Running;
        app.vkPlay_->streaming=true;app.vkPlay_->launchIntent=true;app.deferTeardown=true;
        app.player_.value={true,false,fog::ProviderId::VkPlay};app.vkPlay_->streamGeneration=3;
        auto receipt=std::make_shared<fog::vkplay::StopReceipt>(3,*app.vkPlay_->session.pending);
        app.vkPlay_->stopReceipt=receipt;
        app.stopVkPlay();
        assert(app.streamCloses==1&&app.api->stops==0&&app.api->completes==0&&!app.vkPlay_->work.valid());
        app.inputVkPlay(HidNpadButton_B);
        assert(app.screen_==Screen::VkPlay&&app.sidebar_);
        app.pollVkPlay();
        assert(app.screen_==Screen::VkPlay&&app.sidebar_);
        receipt->publishJoined(true);app.pollVkPlay();
        assert(app.screen_==Screen::VkPlay&&app.sidebar_);
        assert(app.api->stops==0&&app.api->completes==0&&app.vkPlayPending());
        app.player_.value.teardown=false;app.pollVkPlay();app.joined();
        assert(app.api->completes==1&&app.api->stops==0&&!app.vkPlayPending());
    }
    {
        ApplicationController app;app.pending();
        app.api->state.pending->phase=app.vkPlay_->session.pending->phase=fog::vkplay::LaunchPhase::Running;
        app.vkPlay_->streamGeneration=4;
        app.vkPlay_->stopReceipt=std::make_shared<fog::vkplay::StopReceipt>(4,*app.vkPlay_->session.pending);
        app.vkPlay_->stopReceipt->publishJoined(true);
        app.api->completeAction=[&] {app.api->state.storageFailed=true;throw fog::vkplay::ApiError("storage full");};
        app.stopVkPlay();app.joined();
        assert(app.api->completes==1&&app.api->stops==0&&app.vkPlayPending()&&app.vkPlay_->stopReceipt);
        app.api->completeAction={};app.inputVkPlay(HidNpadButton_A);app.joined();
        assert(app.api->completes==2&&app.api->stops==0&&!app.vkPlayPending());
    }
    for(const auto outcome:{fog::vkplay::StopOutcome::Confirmed,fog::vkplay::StopOutcome::Unconfirmed}) {
        ApplicationController app;app.pending();
        app.api->state.pending->phase=app.vkPlay_->session.pending->phase=fog::vkplay::LaunchPhase::Running;
        app.vkPlay_->streamGeneration=9;
        app.vkPlay_->stopReceipt=std::make_shared<fog::vkplay::StopReceipt>(outcome==fog::vkplay::StopOutcome::Confirmed?8:9,*app.vkPlay_->session.pending);
        app.vkPlay_->stopReceipt->publishJoined(outcome==fog::vkplay::StopOutcome::Confirmed);
        app.stopVkPlay();app.joined();
        assert(app.api->stops==1&&app.api->completes==0&&!app.vkPlayPending());
    }
    {
        ApplicationController app;app.vkPlay_->queue.position=99;
        app.launchVkPlay();assert(app.vkPlay_->queue.position==0);app.joined();
        assert(app.vkPlay_->queue.position==8);
    }
    {
        ApplicationController app;
        app.api->queued={fog::vkplay::QueueStatus::Waiting,"active",{},0,912,0};
        app.launchVkPlay();app.joined();
        assert(app.screen_==Screen::VkPlayQueue&&app.vkPlay_->queue.savingPreviousGame());
        assert(app.vkPlay_->session.pending->launcherId==237&&app.api->launches==0&&app.api->stops==0);
        app.vkPlay_->pollAt=std::chrono::steady_clock::now()-1s;
        app.pollVkPlay();app.joined();
        assert(app.api->queues==1&&app.vkPlay_->queue.savingPreviousGame()&&app.api->stops==0);
        app.api->queued={fog::vkplay::QueueStatus::Ready,"allowed",{},3,912,0};
        app.vkPlay_->pollAt=std::chrono::steady_clock::now()-1s;
        app.pollVkPlay();app.joined();app.joined();
        assert(app.api->launches==1&&app.streamStarts==1&&app.api->stops==0);
        assert(app.vkPlay_->session.pending->launcherId==237&&!app.vkPlay_->queue.savingPreviousGame());
    }
    {
        ApplicationController app;
        app.api->queued={fog::vkplay::QueueStatus::Waiting,"active",{},0,912,0};
        app.launchVkPlay();app.joined();
        app.inputVkPlay(HidNpadButton_B);app.joined();
        assert(app.api->stops==1&&app.api->launches==0&&!app.vkPlayPending());
    }
    {
        ApplicationController app;
        std::promise<void> entered,release;
        auto signalled=entered.get_future();auto released=release.get_future().share();
        app.api->enqueueAction=[&]{entered.set_value();released.wait();};
        app.api->queued.state=fog::vkplay::QueueStatus::Ready;
        app.screen_=Screen::VkPlayDetail;app.launchVkPlay();
        assert(signalled.wait_for(2s)==std::future_status::ready);
        assert(app.vkPlayPreventsExit());
        app.inputVkPlay(HidNpadButton_B);
        assert(app.vkPlay_->stopping&&app.api->launches==0);
        release.set_value();app.joined();
        if(app.vkPlay_->work.valid())app.joined();
        assert(app.api->enqueues==1&&app.api->launches==0&&app.api->stops==1&&!app.vkPlayPending());
        assert(app.streamStarts==0);
    }
    {
        ApplicationController app;app.pending();
        bool expired=true;
        app.api->stopAction=[&]{if(expired)throw fog::vkplay::ApiError("sign-in expired",401);};
        app.stopVkPlay();app.joined();
        assert(app.screen_==Screen::VkPlayRecovery&&app.vkPlayPending()&&app.api->stops==1);
        app.inputVkPlay(HidNpadButton_Y);app.joined();
        assert(app.screen_==Screen::VkPlayAuth&&app.vkPlay_->loginActive);
        app.vkPlay_->pollAt=std::chrono::steady_clock::now()-1s;app.pollVkPlay();app.joined();
        assert(app.screen_==Screen::VkPlayRecovery&&app.api->verifies==1&&app.vkPlayPending());
        assert(app.api->state.pending->userId=="same-user");
        expired=false;app.inputVkPlay(HidNpadButton_A);app.joined();
        assert(app.api->stops==2&&!app.vkPlayPending()&&app.api->launches==0);
    }
    {
        ApplicationController app;app.pending();
        app.player_.value={true,false,fog::ProviderId::Mts};
        app.rentalSession_.value.pending=true;
        app.stopVkPlay();app.joined();
        assert(app.player_.cancellations==0&&app.streamCloses==0&&app.player_.snapshot().ownsRental);
        assert(!app.vkPlayPending());
    }
    {
        ApplicationController app;app.screen_=Screen::VkPlayDetail;
        app.vkPlay_->session.authenticated=app.api->state.authenticated=false;
        app.launchVkPlay();app.joined();
        assert(app.screen_==Screen::VkPlayAuth);
        app.vkPlay_->pollAt=std::chrono::steady_clock::now()-1s;app.pollVkPlay();app.joined();
        assert(app.screen_==Screen::VkPlayDetail&&app.vkPlay_->session.authenticated);
        assert(app.api->enqueues==0&&app.api->launches==0&&app.streamStarts==0&&!app.vkPlayPending());
    }
    {
        ApplicationController app;
        app.vkPlay_->catalog.page=2;app.vkPlay_->catalog.hasNext=true;
        app.vkPlay_->catalog.items.assign(16,app.vkPlay_->game);app.vkPlay_->selected=9;
        app.vkPlay_->search="old";app.inputVkPlay(HidNpadButton_R);app.joined();
        assert(app.api->requestedPage==3&&app.api->requestedSearch=="old"&&app.api->requestedPageSize==16);
        assert(app.vkPlay_->selected==0);
        keyboardAnswer="racing";app.inputVkPlay(HidNpadButton_X);app.joined();
        assert(app.api->requestedPage==1&&app.api->requestedSearch=="racing"&&app.vkPlay_->selected==0);
        app.api->page.items.assign(3,app.vkPlay_->game);app.loadVkCatalog();app.joined();
        app.inputVkPlay(HidNpadButton_Right);app.inputVkPlay(HidNpadButton_Down);
        assert(app.vkPlay_->selected==1);
        app.inputVkPlay(HidNpadButton_A);app.joined();
        assert(app.screen_==Screen::VkPlayDetail&&app.api->enqueues==0);
    }
    {
        ApplicationController app;app.screen_=Screen::VkPlayDetail;
        app.rentalSession_.value.pending=true;app.launchVkPlay();
        assert(app.api->enqueues==0&&!app.vkPlay_->work.valid());
        app.rentalSession_.value.pending=false;app.player_.value.ownsRental=true;app.launchVkPlay();
        assert(app.api->enqueues==0);
        app.player_.value.ownsRental=false;app.pending();
        assert(!app.vkPlayBlocksLaunch());
        app.vkPlay_->session.pending.reset();app.vkPlay_->initialized=false;
        assert(!app.vkPlayBlocksLaunch());
        app.launchVkPlay();assert(app.api->enqueues==0);
        app.vkPlay_->initialized=true;app.vkPlay_->session.storageFailed=true;
        assert(!app.vkPlayBlocksLaunch());app.launchVkPlay();assert(app.api->enqueues==0);
    }
    {
        ApplicationController app;app.pending();
        app.vkPlay_->launchIntent=true;app.vkPlay_->stopAttempted=true;
        assert(!app.vkPlayPreventsExit());
        std::promise<VkResult> promise;app.vkPlay_->work=promise.get_future();
        assert(app.vkPlayPreventsExit());
        promise.set_value({});app.vkPlay_->work.get();
        assert(!app.vkPlayPreventsExit());
    }
    {
        ApplicationController app;app.vkPlay_->streaming=true;app.pending();
        assert(app.vkPlayOwnsStream()&&app.vkPlayPreventsExit());
        app.stopVkPlay();app.joined();
        assert(app.player_.cancellations==1&&app.streamCloses==1&&!app.vkPlayPreventsExit());
        app.shutdownVkPlay();assert(app.api->cancelled&&app.vkPlay_->shutdown);
    }
    {
        ApplicationController app;app.screen_=Screen::VkPlayDetail;
        app.vkPlay_->game.webRtcAvailable=false;
        app.vkPlay_->session.authenticated=false;
        app.launchVkPlay();
        assert(app.api->logins==0&&app.api->enqueues==0&&!app.vkPlay_->error.empty());
    }
    {
        ApplicationController app;app.pending();
        app.vkPlay_->launchIntent=true;app.screen_=Screen::VkPlayQueue;
        app.api->queueAction=[]{throw fog::vkplay::ApiError("network",503);};
        for(unsigned retry=1;retry<=6;++retry){
            app.vkPlay_->pollAt=std::chrono::steady_clock::now()-1s;
            app.pollVkPlay();app.joined();
            assert(app.api->stops==0&&app.vkPlayPending());
            if(retry<=5){
                assert(app.screen_==Screen::VkPlayQueue&&app.vkPlay_->launchIntent);
                assert(app.vkPlay_->pollAt>std::chrono::steady_clock::now());
                app.pollVkPlay();assert(!app.vkPlay_->work.valid());
            }
        }
        assert(app.screen_==Screen::VkPlayRecovery&&!app.vkPlay_->launchIntent);
        assert(!app.vkPlayBlocksLaunch()&&!app.vkPlayPreventsExit());
        app.inputVkPlay(HidNpadButton_X);
        assert(app.vkPlay_->confirmForgetPending&&app.api->forgets==0);
        app.inputVkPlay(HidNpadButton_B);
        assert(!app.vkPlay_->confirmForgetPending&&app.vkPlayPending());
        app.inputVkPlay(HidNpadButton_X);app.inputVkPlay(HidNpadButton_A);app.joined();
        assert(app.api->forgets==1&&!app.vkPlayPending()&&app.api->stops==0);
    }
    {
        ApplicationController app;app.pending();app.screen_=Screen::VkPlayRecovery;
        app.vkPlay_->streaming=true;app.inputVkPlay(HidNpadButton_X);
        assert(!app.vkPlay_->confirmForgetPending);
        app.vkPlay_->streaming=false;app.vkPlay_->launchIntent=true;
        app.inputVkPlay(HidNpadButton_X);assert(!app.vkPlay_->confirmForgetPending);
        app.vkPlay_->stopAttempted=true;
        std::promise<VkResult> promise;app.vkPlay_->work=promise.get_future();
        app.inputVkPlay(HidNpadButton_X);assert(!app.vkPlay_->confirmForgetPending);
        promise.set_value({});app.vkPlay_->work.get();
    }
    {
        ApplicationController app;app.loginVkPlay();app.joined();
        app.api->verifyAction=[]{throw fog::vkplay::ApiError("secret-do-not-log",0,7,fog::vkplay::AuthStage::Exchange,24);};
        app.vkPlay_->pollAt=std::chrono::steady_clock::now()-1s;app.pollVkPlay();app.joined();
        assert(app.vkPlay_->loginActive&&app.vkPlay_->pollFailures==1);
        assert(app.diagnostics.back()=="VK Play request failed operation=4 auth_stage=3 http=0 curl=7 os_errno=24 reason=0 storage_failed=0");
        for(const auto& line:app.diagnostics)assert(line.find("secret-do-not-log")==std::string::npos);
        app.api->verifyAction={};app.vkPlay_->pollAt=std::chrono::steady_clock::now()-1s;
        app.pollVkPlay();app.joined();
        assert(!app.vkPlay_->loginActive&&app.vkPlay_->pollFailures==0);
        assert(app.api->enqueues==0&&app.api->launches==0);
    }
    {
        ApplicationController app;app.pending();app.screen_=Screen::Games;
        app.rentalSession_.value.pending=true;
        app.vkPlay_->initialized=false;
        app.startVkWork(VkOperation::Restore,[](auto& api,auto&){api.restore();});app.joined();
        assert(app.screen_==Screen::Games);
        app.stopVkPlay();app.joined();assert(app.screen_==Screen::Games);
    }
    for(const auto phase : {fog::vkplay::LaunchPhase::Queued,fog::vkplay::LaunchPhase::Launching,fog::vkplay::LaunchPhase::Running}) {
      for(const auto startupScreen : {Screen::Games,Screen::Consent}) {
        for(const bool profileFailed : {false,true}) {
            ApplicationController app;app.screen_=startupScreen;app.sidebar_=true;
            app.vkPlay_->initialized=false;
            app.api->state.pending=fog::vkplay::PendingLaunch{237,"same-user","Steam",phase};
            if(profileFailed)app.api->restoreAction=[]{throw fog::vkplay::ApiError("sign in expired",401);};
            app.startVkWork(VkOperation::Restore,[](auto& api,auto&){api.restore();});app.joined();
            assert(app.screen_==Screen::VkPlayRecovery&&app.nav_==3&&!app.sidebar_);
            assert(app.vkPlayPending()&&!app.vkPlayBlocksLaunch()&&!app.vkPlayPreventsExit());
            assert(app.api->stops==0&&app.api->launches==0);
            // Dismissing the initial notice must not cause later restore results
            // to take the catalog screen back from the user.
            app.screen_=Screen::Games;
            app.startVkWork(VkOperation::Restore,[](auto& api,auto&){api.restore();});app.joined();
            assert(app.screen_==Screen::Games);
        }
      }
    }
    for(const auto provider : {fog::ProviderId::Mts,fog::ProviderId::FogHub}) {
        ApplicationController app;app.pending();app.screen_=Screen::Streaming;
        app.vkPlay_->initialized=false;app.player_.value={true,false,provider};
        app.startVkWork(VkOperation::Restore,[](auto& api,auto&){api.restore();});app.joined();
        assert(app.screen_==Screen::Streaming&&app.player_.value.ownsRental);
        assert(app.api->stops==0&&app.player_.cancellations==0);
    }
    {
        ApplicationController app;app.pending();app.screen_=Screen::Games;
        app.vkPlay_->initialized=false;app.player_.value.teardown=true;
        app.startVkWork(VkOperation::Restore,[](auto& api,auto&){api.restore();});app.joined();
        assert(app.screen_==Screen::Games);
    }
    {
        ApplicationController app;app.pending();app.screen_=Screen::Auth;
        app.vkPlay_->initialized=false;
        app.startVkWork(VkOperation::Restore,[](auto& api,auto&){api.restore();});app.joined();
        assert(app.screen_==Screen::Auth);
    }
    {
        ApplicationController app;app.screen_=Screen::Games;
        app.vkPlay_->initialized=false;app.vkPlay_->session.storageFailed=true;
        app.vkPlay_->refreshAt=std::chrono::steady_clock::now()-1s;
        app.pollVkPlay();app.joined();
        assert(app.api->restores==1&&app.vkPlay_->initialized&&app.screen_==Screen::Games);
        assert(!app.vkPlayBlocksLaunch());
    }
    {
        ApplicationController app;app.vkPlay_->initialized=false;
        app.api->restoreAction=[&]{app.api->state.storageFailed=true;throw fog::vkplay::ApiError("cannot read storage");};
        app.startVkWork(VkOperation::Restore,[](auto& api,auto&){api.restore();});app.joined();
        assert(app.screen_==Screen::VkPlayRecovery&&!app.vkPlay_->initialized);
        app.inputVkPlay(HidNpadButton_X);app.inputVkPlay(HidNpadButton_A);app.joined();
        assert(app.api->forgets==1&&!app.vkPlay_->session.storageFailed&&app.vkPlay_->initialized);
    }
    {
        ApplicationController app;app.pending();app.screen_=Screen::VkPlayQueue;
        app.vkPlay_->launchIntent=true;app.vkPlay_->pollFailures=5;
        std::promise<void> entered,release;
        auto enteredFuture=entered.get_future();auto released=release.get_future().share();
        app.api->queueAction=[&]{entered.set_value();released.wait();throw fog::vkplay::ApiError("temporary",503);};
        app.vkPlay_->pollAt=std::chrono::steady_clock::now()-1s;app.pollVkPlay();
        assert(enteredFuture.wait_for(2s)==std::future_status::ready);
        app.inputVkPlay(HidNpadButton_B);release.set_value();app.joined();
        if(app.vkPlay_->work.valid())app.joined();
        assert(app.api->stops==1&&!app.vkPlayPending()&&app.api->launches==0);
    }
    {
        ApplicationController app;app.pending();app.screen_=Screen::Streaming;
        app.vkPlay_->streaming=true;app.vkPlay_->launchIntent=true;
        app.player_.value={true,false,fog::ProviderId::VkPlay};
        std::promise<void> entered,release;
        auto enteredFuture=entered.get_future();auto released=release.get_future().share();
        app.api->stopAction=[&]{entered.set_value();released.wait();throw fog::vkplay::ApiError("not found",404);};
        app.stopVkPlay();
        assert(enteredFuture.wait_for(2s)==std::future_status::ready);
        assert(app.streamCloses==1&&!app.vkPlay_->streaming&&app.screen_==Screen::VkPlayRecovery);
        app.inputVkPlay(HidNpadButton_B);
        assert(app.screen_==Screen::VkPlay&&app.sidebar_&&app.vkPlayPending());
        assert(app.vkPlay_->work.valid()&&app.api->stops==1&&app.api->forgets==0);
        release.set_value();app.joined();
        assert(app.screen_==Screen::VkPlay&&app.sidebar_&&app.vkPlayPending());
        assert(!app.vkPlay_->error.empty()&&!app.vkPlayBlocksLaunch()&&!app.vkPlayPreventsExit());
        app.openVkPlay();
        assert(app.screen_==Screen::VkPlayRecovery&&!app.sidebar_&&app.vkPlayPending());
        app.inputVkPlay(HidNpadButton_B);
        assert(app.screen_==Screen::VkPlay&&app.sidebar_&&app.vkPlayPending());
        assert(app.api->stops==1&&app.api->forgets==0);
    }
    std::cout<<"VK controller actual methods passed cancellation, recovery confirmation, retries, WebRTC launch gate, storage recovery and provider isolation\n";
}
'''
with tempfile.TemporaryDirectory(prefix='fog-vk-controller-') as directory:
    path = Path(directory)
    (path / 'test.cpp').write_text(harness)
    sanitizers = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if os.environ.get('SANITIZE') == '1' else []
    subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread', *sanitizers,
                    '-I' + str(root / 'src'), str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True, timeout=20)
