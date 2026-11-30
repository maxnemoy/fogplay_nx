#include "core/constants/app_info.hpp"
#include "features/catalog/presentation/genre_text.hpp"
#include "features/settings/presentation/settings_text.hpp"
#include "features/settings/presentation/rumble_text.hpp"
#include "features/settings/presentation/controller_text.hpp"
#include "core/constants/ui_text.hpp"
#include "app/application_controller.hpp"
#include "features/playstation/presentation/catalog_view.hpp"
#include "features/session/presentation/session_rating_text.hpp"
#include <iomanip>
#include <sstream>

namespace uiText = ::fog::constants::ui;

namespace fogplay {
namespace {
const char* providerLabel(fog::ProviderId provider) {
    return provider == fog::ProviderId::FogHub ? "FogHub" : "МТС Fog Play";
}
std::string profileBalance(const std::optional<fog::UserProfile>& profile) {
    if (!profile) return "Баланс не загружен";
    if (!profile->balance) return "Баланс недоступен";
    std::ostringstream amount;
    amount << std::fixed << std::setprecision(2) << static_cast<double>(profile->balance->minorUnits)/100.0;
    return "Баланс: " + amount.str() + " " + profile->balance->currency;
}
bool routineStatus(const std::string& value) {
    // Explicitly known success/instruction copy only: unknown errors stay visible.
    for (const auto* routine : {uiText::Common::Ready, uiText::Profile::SessionHistory, uiText::Settings::LayoutSaved,
            uiText::Profile::SignedOut,
            uiText::Profile::AuthSaved,
            uiText::Stream::ConnectingMenuHint,
            uiText::Stream::RestoredMenuHint})
        if (value == routine) return true;
    return value.empty();
}
}

void ApplicationController::drawStreamOverlay(const fog::stream::Player::Snapshot& playback) {
    using Mode = fog::stream::OverlayMode;
    const bool tracePaint = menuPaintedTransition_ != menuTransitions_;
    if (tracePaint) traceStreamMenu("paint-begin");
    if (overlay_.mode() == Mode::Mouse) {
        const int x = static_cast<int>(pointerX_), y = static_cast<int>(pointerY_);
        SDL_SetRenderDrawColor(rt_.renderer,0,0,0,255);
        SDL_Rect border{x-7,y-7,15,15}; SDL_RenderDrawRect(rt_.renderer,&border);
        SDL_SetRenderDrawColor(rt_.renderer,255,255,255,255);
        SDL_RenderDrawLine(rt_.renderer,x-6,y,x+6,y);
        SDL_RenderDrawLine(rt_.renderer,x,y-6,x,y+6);
    }
    if (overlay_.mode() == Mode::ImageSettings && player_.inputSink())
        overlay_.setVideoStatus(player_.qualityStatus());
    // Mouse instructions fade so they do not obscure remote fields/taskbar.
    if (overlay_.mode() != Mode::Mouse || std::chrono::steady_clock::now()-overlayHintAt_ < std::chrono::seconds(5))
        overlay_.paint(ui_,rt_.renderer);
    if (playback.recovering) {
        const auto attempt = playback.connecting ? playback.attempts :
            std::min(playback.attempts+1,3u);
        box(0,0,1280,82,{23,32,46,255});
        text(uiText::Stream::ReconnectAttemptPrefix + std::to_string(attempt) + uiText::Stream::ReconnectAttemptSuffix,20,8,accent,1240);
        text(uiText::Stream::ReconnectLimitHint,20,44,white,1240);
    } else if (playback.videoRecovering || playback.lossWaiting) {
        box(0,0,1280,45,{23,32,46,255});
        text(uiText::Stream::RecoveringVideo,20,8,accent,1240);
    } else if (!overlayNotice_.empty() && std::chrono::steady_clock::now()-overlayNoticeAt_ < std::chrono::seconds(4)) {
        box(0,0,1280,45,{23,32,46,255}); text(overlayNotice_,20,8,accent,1240);
    }
    ++menuPaints_;
    if (tracePaint) {
        traceStreamMenu("paint-complete");
        menuPaintedTransition_ = menuTransitions_;
    }
}

void ApplicationController::text(const std::string& value, int x, int y, SDL_Color color, int width, bool title) {
    ui_.text(value,x,y,width,color,title,1);
}

void ApplicationController::box(int x, int y, int w, int h, SDL_Color color) {
    SDL_SetRenderDrawColor(rt_.renderer, color.r, color.g, color.b, color.a);
    SDL_Rect rect{x,y,w,h}; SDL_RenderFillRect(rt_.renderer, &rect);
}

SDL_Texture* ApplicationController::cover(const fog::Game& game) {
    return fog::catalogArtwork(game,artwork_,steamArtwork_);
}

void ApplicationController::draw() {
    fog::stream::LoopTiming::Scope artworkScope(loopTiming_, fog::stream::LoopTiming::Stage::Artwork);
    artwork_.update(rt_.renderer);
    artworkScope.finish();
    std::string artworkDiagnostic;
    if (artwork_.pollDiagnostic(artworkDiagnostic)) diagnostic(artworkDiagnostic, 4096);
    bool videoDrawn = false;
    {
        fog::stream::LoopTiming::Scope mediaScope(loopTiming_, fog::stream::LoopTiming::Stage::MediaDraw,
            screen_ == Screen::Streaming && player_.mediaView());
        if (screen_ == Screen::Streaming && player_.mediaView()) videoDrawn = player_.presentation()->draw();
    }
    if (videoDrawn) {
        const auto playback = player_.snapshot();
        fog::stream::LoopTiming::Scope overlayScope(loopTiming_, fog::stream::LoopTiming::Stage::Overlay);
        if (overlay_.mode() == fog::stream::OverlayMode::Closed && playback.transportAgeMs < 12000) {
            box(0,665,1280,55,{23,32,46,255});
            text(uiText::Stream::OverlayMenuHint,30,680,accent);
        }
        drawStreamOverlay(playback);
        overlayScope.finish();
        const auto presentStarted = std::chrono::steady_clock::now();
        fog::stream::LoopTiming::Scope presentScope(loopTiming_, fog::stream::LoopTiming::Stage::Present);
        player_.presentation()->present();
        player_.presentationCompleted(std::chrono::steady_clock::now());
        streamMenuPresented(true);
        presentTiming_.record(presentStarted);
        presentScope.finish();
        const auto presented = player_.snapshot();
        loopTiming_.presented(presented.progress.presented,
            !rentalSession_.requested() && !presented.recovering && !presented.videoRecovering &&
            !presented.lossWaiting && !presented.progress.waiting &&
            (overlay_.mode() == fog::stream::OverlayMode::Closed || overlay_.mode() == fog::stream::OverlayMode::Mouse),
            std::chrono::steady_clock::now());
        return;
    }
    const auto playback = player_.snapshot();
    loopTiming_.suspendPresentation();
    fog::ui::Chrome chrome;
    chrome.sidebarExpanded = sidebar_; chrome.sidebarFocused = sidebar_;
    const bool isFogHub = selectedProvider_ == fog::ProviderId::FogHub;
    const bool signedIn = activeServices().auth().authenticated();
    chrome.showPlayStation = !isFogHub;
    if (isFogHub) chrome.alternateBrand = "FOGPLAY NX";
    chrome.account = vkPlayScreen() && vkPlay_ ? (vkPlay_->session.authenticated ? "VK Play" : uiText::Profile::SignInAccount) :
        signedIn ? providerLabel(selectedProvider_) : uiText::Profile::SignInAccount;
    chrome.title = uiText::Catalog::Title;
    chrome.section = fog::ui::Section::Games;
    if (isFogHub && (screen_ == Screen::Games || screen_ == Screen::History || screen_ == Screen::GameDetail ||
        screen_ == Screen::Computers || screen_ == Screen::Details || screen_ == Screen::Sessions))
        chrome.subtitle = providerLabel(selectedProvider_);
    if (screen_ == Screen::Computers || screen_ == Screen::Details || screen_ == Screen::GameDetail) { chrome.title = selectedGameName_; chrome.section = fog::ui::Section::Computers; }
    if (screen_ == Screen::PlayStation || screen_ == Screen::PlayStationDetails) {
        chrome.title = "PLAYSTATION"; chrome.section = fog::ui::Section::PlayStation;
        chrome.subtitle = playStationPending_.valid() ? uiText::PlayStation::RefreshingServers : uiText::PlayStation::SourceStatus;
        chrome.hints = uiText::PlayStation::CatalogHints;
    }
    if (screen_ == Screen::Profile) {
        chrome.title = "ПРОФИЛЬ";
        chrome.hints = rentalSession_.state().pending ?
            (rentalSession_.paused() ? "A — вход / обновить · X — сменить аккаунт · R — проверить · B — назад" :
                "A — вход / обновить · R — проверить аренду · B — назад") :
            loginProvider_ == fog::ProviderId::FogHub ? "A — вход / обновить · R — оценить сеанс · X — выйти · B — назад" : "A — вход / обновить · X — выйти · R — аренды · B — назад";
    }
    if (screen_ == Screen::SessionRating) {
        chrome.title = fog::rating::text::Title;
        chrome.hints = rating_.state() == fog::rating::State::Submitting ? fog::rating::text::Sending :
            rating_.state() == fog::rating::State::Loading ? fog::rating::text::LoadingHint :
            rating_.state() == fog::rating::State::LoadFailed ? fog::rating::text::RetryHint :
            rating_.state() == fog::rating::State::Sent || rating_.state() == fog::rating::State::None ?
                fog::rating::text::DoneHint : fog::rating::text::ChoiceHint;
    }
    if (screen_ == Screen::History) {
        chrome.title = uiText::Profile::HistoryTitle;
        chrome.section = fog::ui::Section::History;
        if (isFogHub) chrome.hints = "A — оценить завершённую аренду · X — обновить · B — меню";
    }
    if (screen_ == Screen::Settings || screen_ == Screen::ImageSettings || screen_ == Screen::ConnectionSettings || screen_ == Screen::RumbleSettings || screen_ == Screen::ControllerSettings) {
        chrome.title = screen_ == Screen::ImageSettings ? uiText::Settings::ImageTitle :
            screen_ == Screen::ConnectionSettings ? uiText::Settings::ConnectionTitle :
            screen_ == Screen::RumbleSettings ? fog::rumble::text::Title :
            screen_ == Screen::ControllerSettings ? fog::controller::text::Title : uiText::Settings::Title;
        chrome.section = fog::ui::Section::Settings;
    }
    if (screen_ == Screen::Settings) chrome.hints = "A — открыть или переключить · B — меню";
    if (screen_ == Screen::ConnectionSettings) chrome.hints = uiText::Settings::ConnectionHints;
    if (screen_ == Screen::ImageSettings) chrome.hints = uiText::Settings::ImageHints;
    if (screen_ == Screen::RumbleSettings) chrome.hints = fog::rumble::text::Hints;
    if (screen_ == Screen::ControllerSettings) chrome.hints = uiText::Settings::ImageHints;
    if (vkPlayScreen()) {
        chrome.title = "VK PLAY"; chrome.section = fog::ui::Section::VkPlay;
        chrome.subtitle = vkPlay_ && vkPlay_->session.authenticated ? "Вход выполнен" : "Вход по коду с телефона";
        chrome.hints = screen_ == Screen::VkPlay ? "A — карточка · X — поиск · L/R — страницы · Y — аккаунт · B — меню" :
            screen_ == Screen::VkPlayDetail ? "A — подтвердить запуск · ↑/↓ — лаунчер · Y — аккаунт · B — назад" :
            screen_ == Screen::VkPlayQueue ? "B — отменить очередь и запуск" :
            screen_ == Screen::VkPlayAuth ? "A — новый код · B — назад" : "A — подтвердить · B — назад";
        if (screen_ == Screen::VkPlayRecovery && vkPlay_ && !vkPlay_->confirmForgetPending)
            chrome.hints = vkPlay_->session.storageFailed ?
                "A — прочитать повторно · X — сбросить данные · B — меню" :
                "A — остановить · Y — войти · X — забыть запись · B — меню";
    }
    if (sidebar_) chrome.section = std::array<fog::ui::Section,6>{fog::ui::Section::Search,fog::ui::Section::Games,fog::ui::Section::PlayStation,fog::ui::Section::VkPlay,fog::ui::Section::History,fog::ui::Section::Settings}[nav_];
    if (screen_ == Screen::Games) {
        if (!search_.empty()) chrome.title = uiText::Search::TitlePrefix + search_;
        chrome.hints = isFogHub ? "A — выбрать игру · B — меню · X — поиск · Y — аккаунт" : uiText::Catalog::Hints;
        if (!catalog_.error().empty()) chrome.hints += uiText::Common::RetryHintSuffix;
    }
    if (screen_ == Screen::Genres) { chrome.title = uiText::Catalog::GenresTitle; chrome.hints = uiText::Catalog::GenreHints; }
    if (screen_ == Screen::Computers) chrome.hints = isFogHub ?
        "A — выбрать ПК · B — назад · X — обновить · L/R — страницы" : uiText::Server::CatalogHints;
    if (screen_ == Screen::Sessions) {
        chrome.title = uiText::Profile::ActiveSessions;
        if (!sidebar_) chrome.section = fog::ui::Section::Settings;
        chrome.hints = isFogHub ?
            "A — завершить аренду · X — обновить · B — меню" : "A — подключиться · X — обновить · B — меню";
    }
    if (screen_ == Screen::Details) chrome.hints = detailsFromAutomatic_ || isFogHub ? uiText::Server::ConnectHints : uiText::Server::RefreshPingHints;
    if (rentalSession_.state().pending && screen_ != Screen::Profile) chrome.hints = uiText::Server::PendingSessionHints;
    const bool manualFogHub = rentalSession_.state().pairedManualResolution;
    const bool signedInFogHub = pairedServices_ && pairedServices_->auth().authenticated();
    if (screen_ == Screen::ManualResolution && manualFogHub)
        chrome.hints = pending_.valid() ? "" : signedInFogHub ?
            uiText::Server::FogHubManualResolutionConfirmHints : uiText::Server::FogHubManualResolutionSignInHints;
    if (signedIn && authSaveFailed_ && !isFogHub) chrome.subtitle.clear();
    ui_.frame(chrome);
    const auto area = ui_.content();
    if (vkPlayScreen()) {
        drawVkPlay();
    } else if (screen_ == Screen::SessionRating) {
        drawSessionRating();
    } else if (screen_ == Screen::Profile) {
        auto* service = providerServices(loginProvider_);
        const auto& profile = loginProvider_ == fog::ProviderId::FogHub ? foghubProfile_ : mtsProfile_;
        constexpr int top = 150;
        ui_.panel({area.x,top,area.w,165},true);
        ui_.text(providerLabel(loginProvider_),area.x+20,top+14,area.w-40,white,true);
        const bool authenticated = service && service->auth().authenticated();
        ui_.text(authenticated ? (profile ? profile->displayName : "Вход подтверждён") : "Войти в аккаунт",area.x+20,top+65,area.w-40,accent);
        ui_.text(authenticated ? profileBalance(profile) :
            (loginProvider_ == fog::ProviderId::FogHub ? "Логин и пароль" : "Номер телефона и SMS"),area.x+20,top+110,area.w-40,muted);
    } else if (screen_ == Screen::Games) {
        if (!isFogHub) {
            std::vector<std::string> genreLabels;
            for (std::size_t i=0; i<5; ++i) genreLabels.emplace_back(fog::ui::genreLabel(fog::catalogGenres()[i]));
            genreLabels.emplace_back(selectedGenreIndex()>5 ? fog::ui::genreLabel(fog::catalogGenres()[selectedGenreIndex()-1]) : uiText::Catalog::AllGenres);
            ui_.genres(genreLabels,!sidebar_ && genreBarFocused_ ? genreChip_ : SIZE_MAX,selectedGenreChip());
        }
        const auto& recent = recentGames_.items(selectedProvider_);
        const bool strip = homeCatalog_.stripVisible(catalog_,recent.size());
        const bool recentFocused = homeCatalog_.recentFocused(catalog_,recent.size());
        if (strip) {
            std::vector<fog::ui::GameCard> recentCards;
            for (std::size_t index=0; index<recent.size(); ++index) {
                const auto& game = recent[index];
                SDL_Texture* image = nullptr;
                if (index >= homeCatalog_.first() && index < homeCatalog_.first()+fog::HomeCatalogNavigation::VisibleRecent) {
                    image = cover(game.catalogItem());
                }
                recentCards.push_back({game.name,"","",image});
            }
            ui_.recentGames(recentCards,!sidebar_ && !genreBarFocused_ && recentFocused ? homeCatalog_.selected() : recentCards.size(),homeCatalog_.first());
        }
        std::vector<fog::ui::GameCard> cards;
        // Only visible covers are requested; the artwork cache is bounded.
        const auto first = catalog_.first();
        const auto visible = strip ? fog::Catalog::Columns : fog::Catalog::VisibleItems;
        const auto last = std::min(catalog_.items().size(), first + visible);
        cards.reserve(last - first);
        for (auto index = first; index < last; ++index) {
            const auto& game = catalog_.items().at(index);
            cards.push_back({display(game.name),"","",cover(game)});
        }
        if (!cards.empty()) ui_.games(cards,sidebar_ || genreBarFocused_ || recentFocused ? cards.size() : catalog_.selected()-first,0,"",strip ? 386 : 154,strip ? 1 : 2);
        else if (strip) {
            ui_.text(catalog_.busy() || catalogPending_.valid() || pending_.valid() ? uiText::Catalog::LoadingCatalog :
                     !catalog_.error().empty() ? ui_.controllerHints(uiText::Catalog::LoadFailedRetryHint) : ui_.controllerHints(uiText::Search::NoGamesSearchHint),area.x,390,area.w,muted,false,2);
        } else if (catalog_.busy() || catalogPending_.valid() || pending_.valid()) ui_.empty(uiText::Catalog::LoadingGames, ui_.controllerHints(uiText::Catalog::LoadingExplanation));
        else if (!catalog_.error().empty()) ui_.empty(uiText::Catalog::LoadFailed, ui_.controllerHints(uiText::Search::RetrySearchHint));
        else ui_.empty(uiText::Search::NoGames, ui_.controllerHints(uiText::Search::ChangeQueryHint));
    } else if (screen_ == Screen::PlayStation) {
        fog::playstation::drawCatalog(ui_,playStationComputers_,selection_,!sidebar_,playStationPending_.valid());
    } else if (screen_ == Screen::PlayStationDetails && selection_ < playStationComputers_.size()) {
        fog::playstation::drawConfirmation(ui_,playStationComputers_[selection_]);
    } else if (screen_ == Screen::Genres) {
        std::vector<std::string> labels{uiText::Catalog::AllGames};
        for (const auto& genre : fog::catalogGenres()) labels.emplace_back(fog::ui::genreLabel(genre));
        const auto first = genreDialogSelection_ < 12 ? 0 : (genreDialogSelection_/2-5)*2;
        ui_.genreDialog(labels,genreDialogSelection_,first,selectedGenreIndex());
    } else if (screen_ == Screen::GameDetail) {
        fog::ui::GameDetail detail;
        detail.name = selectedGameName_; detail.description = display(detail_.description,"");
        detail.rating = display(detail_.rating,""); detail.ownSteamAccount = ownSteam_;
        const std::array<const char*,3> names{uiText::Server::BestPrice,uiText::Server::Balanced,uiText::Server::Powerful};
        detail.showSteamAccount = !isFogHub;
        if (!isFogHub) {
            for (std::size_t i=0; i<names.size(); ++i) {
                const auto& found = autoComputers_.at(i);
                const bool available = !found.empty();
                detail.choices.push_back({names[i],"",available ? display(found.front().price)+uiText::Common::RublesPerHourSuffix : uiText::Server::None,available});
            }
        }
        ui_.gameDetail(detail,selection_ < 4 ? int(selection_) : -1);
        ui_.button(uiText::Server::All,{area.x,isFogHub ? 309 : 535,area.w,56},isFogHub || selection_ == 4);
    } else if (screen_ == Screen::Computers) {
        std::vector<fog::ui::ComputerCard> cards;
        for (const auto& pc : computers_) {
            cards.push_back({display(pc.name),display(pc.gpu),display(pc.cpu),
                display(pc.price)+uiText::Common::RublesPerHourSuffix,
                isFogHub ? "Moonlight" : "Steam",
                isFogHub ? "" : ownSteam_ ? uiText::Profile::OwnAccount : uiText::Profile::ServerAccount,
                latencyText(pc),!isFogHub || pc.launchable});
        }
        if (!cards.empty()) ui_.computers(cards,selection_);
        else if (pending_.valid()) ui_.empty("Загружаем компьютеры", "Список появится после ответа сервера.");
        else ui_.empty(uiText::Server::NoSuitableServers, ui_.controllerHints(uiText::Server::RefreshPagesHints));
    } else if (screen_ == Screen::Details && selection_ < computers_.size()) {
        const auto& pc = computers_[selection_];
        auto body = display(pc.gpu) + " • " + display(pc.cpu) + "\n";
        if (!pc.price.empty()) body += display(pc.price) + uiText::Server::HourlyPriceSentenceSuffix;
        else body += uiText::Server::Unavailable;
        if (isFogHub && pc.providerPingMs) body += "\nПинг по данным FogHub: " + latencyText(pc);
        if (!isFogHub) {
            body += ownSteam_ ? uiText::Profile::OwnSteamSentence : uiText::Profile::ServerAccountSentence;
            if (!detailsFromAutomatic_) body += "\n" + latencyText(pc) + uiText::Server::PingEstimateSuffix;
        }
        body += uiText::Server::PaidRentalNotice;
        ui_.dialog({uiText::Server::ConnectPrefix + display(pc.name) + "?", body, uiText::Common::Connect, uiText::Common::Back});
    } else if (screen_ == Screen::History) {
        std::vector<fog::ui::HistoryCard> cards;
        if (signedIn) for (const auto& item : history_) {
            const auto duration = item.durationMinutes.empty() ? "" : display(item.durationMinutes) + uiText::Common::MinutesSuffix;
            const auto amount = item.amount.empty() ? "" : display(item.amount) + uiText::Common::RublesSuffix;
            const std::string note = !isFogHub ? "" :
                item.status == fog::HistoryStatus::Active ? "Активна" :
                item.status == fog::HistoryStatus::Finished ? "Завершена" : "Статус не подтверждён";
            cards.push_back({display(item.computerName),display(item.startedAt),display(item.finishedAt),duration,amount,note});
        }
        ui_.history(cards,selection_,selection_/fog::ui::HistoryColumns*fog::ui::HistoryColumns);
        if (cards.empty() && !pending_.valid()) ui_.empty(uiText::Profile::NoSessions, uiText::Profile::HistoryExplanation);
    } else if (screen_ == Screen::Settings) {
        ui_.settings({{uiText::Settings::Image,uiText::Common::Open,uiText::Settings::ImageDescription},{fog::controller::text::Menu,fog::controller::text::profileLabel(controllerSettings_.profile),fog::controller::text::Description},{uiText::Settings::Connection,fog::ui::connectionModeLabel(connectionSettings_),uiText::Settings::ConnectionDescription},{uiText::Profile::ActiveSessions,uiText::Common::Open,isFogHub ? "Список активных аренд и их завершение" : uiText::Profile::ActiveSessionsDescription},{"Аккаунт",providerLabel(selectedProvider_),"Вход, баланс и выход из аккаунта"},{fog::rumble::text::MenuLabel,fog::rumble::text::label(rumbleSettings_.mode),fog::rumble::text::Description},{uiText::Settings::GameProvider,providerLabel(selectedProvider_),gameProviderSaveStatus_.empty() ? ui_.controllerHints(uiText::Settings::GameProviderDescription) : gameProviderSaveStatus_}},selection_);
    } else if (screen_ == Screen::ImageSettings) {
        drawImageSettings();
    } else if (screen_ == Screen::ConnectionSettings) {
        drawConnectionSettings();
    } else if (screen_ == Screen::RumbleSettings) {
        drawRumbleSettings();
    } else if (screen_ == Screen::ControllerSettings) {
        drawControllerSettings();
    } else if (screen_ == Screen::Sessions) {
        for (std::size_t i = selection_/5*5; signedIn && i < sessions_.size() && i < selection_/5*5+5; ++i)
            ui_.button(display(sessions_[i].computerName),{area.x,170+int(i%5)*75,area.w,65},i==selection_);
        if (sessions_.empty() && !pending_.valid()) ui_.empty(uiText::Profile::NoActiveSessions, uiText::Profile::StartRentalHint);
    } else if (screen_ == Screen::ConnectConsent) {
        if (isFogHub) {
            const auto name = signedIn && selection_ < sessions_.size() ? display(sessions_[selection_].computerName) : "FogHub";
            ui_.dialog({"Завершить аренду " + name + "?", uiText::Server::FinishRentalNotice,
                uiText::Server::FinishRental,uiText::Common::Back,true,true});
        } else ui_.dialog({uiText::Server::AdoptRentalTitle,uiText::Server::AdoptRentalNotice,uiText::Common::Connect,uiText::Common::Back});
    } else if (screen_ == Screen::Checkout) {
        // Worker owns the coordinator while a request is running. Never read its mutable result here.
        const bool checkingFogHub = pending_.valid() && task_ == Task::VerifyPairedOffer;
        if (checkingFogHub) {
            ui_.dialog({uiText::Server::ConnectingTitle,checkoutStatus_,"",uiText::Common::Back,false});
        } else {
            std::string hint = rentalSession_.state().pairedPending || isFogHub ?
                "\nПроверьте неподтверждённую аренду в исходном аккаунте FogHub." : ui_.controllerHints(uiText::Server::ManualCheckHint);
            if (manualFogHub && !pending_.valid()) hint += ui_.controllerHints(uiText::Server::FogHubManualResolutionHint);
            ui_.dialog({uiText::Server::ConnectingTitle,checkoutStatus_+hint,
                ui_.controllerHints(uiText::Server::CheckButtonHint),ui_.controllerHints(uiText::Server::FinishButtonHint)});
        }
    } else if (screen_ == Screen::ManualResolution) {
        if (manualFogHub) {
            std::string body = uiText::Server::FogHubManualResolutionNotice;
            if (pending_.valid()) body = uiText::Server::FogHubManualResolutionChecking;
            else if (!signedInFogHub) body += std::string("\n\n") + uiText::Server::FogHubManualResolutionSignIn;
            ui_.dialog({uiText::Server::FogHubManualResolutionTitle,body,
                pending_.valid() ? "" : signedInFogHub ? uiText::Server::ManualResolutionConfirmed : "Профиль FogHub",
                pending_.valid() ? "" : uiText::Common::Back,true,true});
        } else {
            ui_.dialog({uiText::Server::ManualResolutionTitle,uiText::Server::ManualResolutionNotice,
                uiText::Server::ManualResolutionConfirmed,uiText::Common::Back,true,true});
        }
    } else if (screen_ == Screen::StopConfirm) {
        ui_.dialog({uiText::Server::FinishGameSessionTitle,uiText::Server::FinishRentalNotice,uiText::Server::FinishRental,uiText::Common::Continue,true,true});
    } else if (screen_ == Screen::Stopping || screen_ == Screen::Recovery) {
        std::string hint = rentalSession_.state().pairedPending ? status_ : ui_.controllerHints(uiText::Server::TerminationRecoveryHint);
        if (rentalSession_.paused()) {
            hint = uiText::Server::RecoveryPaused;
            if (manualFogHub && !status_.empty() && status_ != uiText::Server::RecoveryPaused)
                hint = status_ + "\n\n" + hint;
            if (!manualFogHub && !pending_.valid() && canManuallyResolveRental()) hint += uiText::Server::RecoveryMtsManualHint;
            hint = ui_.controllerHints(hint);
        }
        if (manualFogHub && !pending_.valid()) hint += ui_.controllerHints(uiText::Server::FogHubManualResolutionHint);
        ui_.dialog({uiText::Server::TerminationUnconfirmed,
            hint,uiText::Common::Check,"",true,true});
    } else if (screen_ == Screen::Streaming) {
        if (playback.teardown)
            ui_.empty(uiText::Stream::StoppingTransport,uiText::Stream::StoppingTransportNotice);
        else if (playback.recovering)
            ui_.empty(uiText::Stream::Reconnecting,uiText::Stream::ReconnectNotice);
        else ui_.empty(uiText::Stream::ConnectingComputer,uiText::Stream::FirstFrameHint);
    } else if (screen_ == Screen::Consent) {
        ui_.dialog({loginProvider_ == fog::ProviderId::FogHub ? "Вход в FogHub" : uiText::Profile::MtsSignInTitle,
            loginProvider_ == fog::ProviderId::FogHub ?
                (rentalSession_.state().pairedPending ?
                    "Войдите в исходный аккаунт FogHub, с которого запускали аренду." :
                    "Введите собственные логин и пароль FogHub на Switch. Сохранённый вход проверяется при запуске.") :
            ui_.controllerHints(uiText::Profile::MtsSignInConsent),uiText::Profile::SignIn,uiText::Common::Back});
    } else if (screen_ == Screen::Auth) {
        ui_.dialog({uiText::Profile::SignInTitle,loginProvider_ == fog::ProviderId::FogHub ?
            (authStep_ == fog::AuthStep::Otp ? ui_.controllerHints("Введите код FogHub из Telegram или VK.") : "FogHub: проверяем вход…") : authStep_ == fog::AuthStep::Captcha ? ui_.controllerHints(uiText::Profile::CaptchaHint) : ui_.controllerHints(uiText::Profile::SmsHint),uiText::Profile::EnterCode,uiText::Common::Back,true,false,captcha_});
    }
    if (signedIn && authSaveFailed_ && screen_ != Screen::Games && screen_ != Screen::Genres)
        ui_.text(uiText::Profile::AuthNotSaved, area.x, 77, area.w-80);
    if (vkPlayScreen() && vkPlay_) {
        const auto& state = *vkPlay_;
        const bool busy = state.work.valid() && state.operation != VkOperation::Verify;
        ui_.status(!state.error.empty() ? state.error : busy ? "VK Play: загрузка…" : state.message,busy,!state.error.empty());
    } else if (screen_ == Screen::Checkout) ui_.status(checkoutStatus_, pending_.valid());
    else if (screen_ == Screen::Games) {
        if (signedIn && authSaveFailed_) ui_.status(uiText::Profile::AuthNotSaved,false,true);
        else if (pending_.valid()) ui_.status(uiText::Common::Loading, true);
        else if (!catalog_.error().empty()) ui_.status(uiText::Catalog::LoadFailedPrefix + catalog_.error(), false, true);
        else if (catalog_.busy() || catalogPending_.valid()) ui_.status(catalog_.items().empty() ? uiText::Catalog::LoadingStatus : uiText::Catalog::LoadMoreStatus, true);
        else if (!routineStatus(status_)) ui_.status(status_);

    } else if ((screen_ == Screen::PlayStation || screen_ == Screen::PlayStationDetails) && !playStationError_.empty())
        ui_.status(playStationError_,false,true);
    else if (screen_ != Screen::Genres && screen_ != Screen::SessionRating && (pending_.valid() || !routineStatus(status_)))
        ui_.status(pending_.valid() ? uiText::Common::Loading : status_, pending_.valid());
    if (playback.teardown && screen_ != Screen::Streaming)
        ui_.status(uiText::Stream::StoppingTransport,true);
    if (screen_ == Screen::Streaming) drawStreamOverlay(playback);
    if (screen_ == Screen::Streaming && player_.mediaView()) player_.presentation()->present();
    else SDL_RenderPresent(rt_.renderer);
    streamMenuPresented(false);
    fogplay::diagnostics::firstUiFramePresented();
}

}
