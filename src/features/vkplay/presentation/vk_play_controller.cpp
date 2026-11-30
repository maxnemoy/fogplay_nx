#include "app/application_controller.hpp"
#include "features/vkplay/infrastructure/vk_api.hpp"

namespace fogplay {
namespace {
std::int64_t vkNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}
}

bool ApplicationController::vkPlayScreen() const {
    return screen_ == Screen::VkPlay || screen_ == Screen::VkPlayDetail ||
        screen_ == Screen::VkPlayAuth || screen_ == Screen::VkPlayQueue ||
        screen_ == Screen::VkPlayRecovery || screen_ == Screen::VkPlayLogout;
}

void ApplicationController::startVkWork(VkOperation operation,
        std::function<void(fog::vkplay::Api&, VkResult&)> action) {
    if (!vkPlay_ || vkPlay_->work.valid() || vkPlay_->shutdown) return;
    auto& state = *vkPlay_;
    auto api = state.api;
    state.error.clear();
    state.operation = operation;
    state.work = std::async(std::launch::async,[api,action = std::move(action)] {
        fog::diagnostics::observeThread("vkplay-api");
        VkResult result;
        try { action(*api,result); }
        catch (const fog::vkplay::ApiError& error) {
            result.error = error.what(); result.errorStatus = error.status();
            result.errorHttpStatus = error.diagnosticStatus();
            result.errorOsCode = error.osError();
            result.errorCurlCode = error.curlCode();
            result.errorAuthStage = static_cast<int>(error.stage());
            result.errorReason = static_cast<int>(error.reason());
        }
        catch (...) { result.error = "VK Play: запрос не выполнен. Повторите попытку."; }
        result.session = api->snapshot();
        return result;
    });
}

void ApplicationController::openVkPlay() {
    latency_.cancel();
    nav_ = 3; sidebar_ = false; status_.clear();
    if (vkPlay_) vkPlay_->confirmForgetPending = false;
    screen_ = vkPlayPending() || (vkPlay_ && vkPlay_->session.storageFailed) ? Screen::VkPlayRecovery : Screen::VkPlay;
    if (!vkPlay_ || vkPlay_->work.valid()) return;
    if (!vkPlay_->initialized) {
        startVkWork(VkOperation::Restore,[](auto& api, auto&) { api.restore(); });
    } else if (!vkPlay_->catalogLoaded && !vkPlayPending()) loadVkCatalog();
}

void ApplicationController::loadVkCatalog(int page) {
    if (!vkPlay_ || vkPlay_->work.valid() || vkPlayPending()) return;
    const auto query = vkPlay_->search;
    startVkWork(VkOperation::Catalog,[query,page](auto& api, auto& result) {
        result.page = api.games(query,page,16);
    });
}

void ApplicationController::loginVkPlay() {
    if (!vkPlay_ || vkPlay_->work.valid()) return;
    auto& state = *vkPlay_;
    state.loginReturnDetail = screen_ == Screen::VkPlayDetail;
    state.challenge = {}; state.loginActive = true; state.pollFailures = 0;
    screen_ = Screen::VkPlayAuth; sidebar_ = false;
    startVkWork(VkOperation::Login,[](auto& api, auto& result) { result.challenge = api.beginLogin(); });
}

void ApplicationController::launchVkPlay() {
    if (!vkPlay_ || !vkPlay_->initialized || vkPlay_->session.storageFailed || vkPlay_->work.valid() || vkPlayPending() || rentalSession_.state().pending ||
        pending_.valid() || player_.snapshot().ownsRental || player_.snapshot().teardown ||
        appletGetFocusState() != AppletFocusState_InFocus || exitAfterStop_ || shutdownDone_) return;
    auto& state = *vkPlay_;
    if (!state.game.webRtcAvailable) {
        state.error = "Эта игра недоступна для подключения со Switch.";
        return;
    }
    if (!state.session.authenticated) { loginVkPlay(); return; }
    if (state.game.maintenance || state.launcher >= state.game.launchers.size()) return;
    const auto launcher = state.game.launchers[state.launcher];
    if (launcher.maintenance) return;
    armExitHandling();
    state.launchIntent = true; state.stopping = false; state.stopAttempted = false; state.pollFailures = 0;
    state.queue = {}; state.stopReceipt.reset(); state.closingTransport = false;
    screen_ = Screen::VkPlayQueue;
    const auto name = state.game.name;
    startVkWork(VkOperation::Enqueue,[launcher,name](auto& api, auto& result) {
        result.queue = api.enqueue(launcher.id,name);
    });
}

void ApplicationController::stopVkPlay() {
    if (!vkPlay_ || !vkPlayPending()) return;
    auto& state = *vkPlay_;
    const bool initialStop = !state.stopping;
    state.stopping = true;
    state.loginActive = false;
    if (state.streaming) player_.cancel();
    const auto playback = player_.snapshot();
    if (initialStop && !rentalSession_.state().pending && (!playback.ownsRental || playback.provider == fog::ProviderId::VkPlay)) {
        screen_ = Screen::VkPlayRecovery;
        sidebar_ = false;
    }
    if (state.streaming) {
        // Closing this owned transport performs the VK stop handshake on the
        // existing reaper. HTTP recovery is considered only after it joins.
        state.closingTransport = true;
        closeStream();
        state.streaming = false; state.playUrl.clear();
    }
    if (state.closingTransport) {
        if (player_.snapshot().teardown) return;
        state.closingTransport = false;
    }
    if (state.work.valid() || state.stopAttempted) return;
    const auto receipt = state.stopReceipt;
    const bool confirmed = receipt && receipt->generation == state.streamGeneration &&
        receipt->outcome() == fog::vkplay::StopOutcome::Confirmed;
    state.stopAttempted = true;
    if (confirmed) {
        const auto expected = receipt->expected;
        startVkWork(VkOperation::Stop,[expected](auto& api, auto&) { api.completeStopped(expected); });
    } else startVkWork(VkOperation::Stop,[](auto& api, auto&) { api.stopPending(); });
}

void ApplicationController::pollVkPlay() {
    if (!vkPlay_ || vkPlay_->shutdown) return;
    auto& state = *vkPlay_;
    if (state.work.valid()) {
        if (state.work.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        const auto operation = state.operation;
        const bool initialRestore = operation == VkOperation::Restore && !state.initialized;
        auto result = state.work.get();
        state.session = std::move(result.session);
        state.error = std::move(result.error);
        state.refreshAt = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        const bool showRestoreRecovery = !rentalSession_.state().pending &&
            !player_.snapshot().ownsRental && !player_.snapshot().teardown &&
            (vkPlayScreen() || (initialRestore && state.session.pending &&
                (screen_ == Screen::Games || screen_ == Screen::Consent)));
        if (operation == VkOperation::Restore) state.initialized = !state.session.storageFailed;
        if (!state.error.empty()) {
            // Only enum values and numeric codes are logged. OAuth codes,
            // responses, credentials and exception text stay out of diagnostics.
            diagnostic("VK Play request failed operation=" + std::to_string(static_cast<int>(operation)) +
                " auth_stage=" + std::to_string(result.errorAuthStage) +
                " http=" + std::to_string(result.errorHttpStatus) +
                " curl=" + std::to_string(result.errorCurlCode) +
                " os_errno=" + std::to_string(result.errorOsCode) +
                " reason=" + std::to_string(result.errorReason) +
                " storage_failed=" + std::to_string(state.session.storageFailed));
            if ((operation == VkOperation::Queue && !state.stopping) || operation == VkOperation::Verify) {
                const bool transient = result.errorStatus == 0 || result.errorStatus == 408 ||
                    result.errorStatus == 429 || result.errorStatus >= 500;
                if (transient && ++state.pollFailures <= 5) {
                    const auto delay = std::min(30u,1u << state.pollFailures);
                    state.pollAt = std::chrono::steady_clock::now() + std::chrono::seconds(delay);
                    state.error = operation == VkOperation::Queue ?
                        "Не удалось проверить очередь. Повторим запрос автоматически." :
                        "Не удалось проверить вход. Повторим запрос автоматически.";
                    return;
                }
                state.pollFailures = 0;
                if (operation == VkOperation::Queue) {
                    state.launchIntent = false; state.stopping = false; state.stopAttempted = true;
                    if (vkPlayScreen()) screen_ = Screen::VkPlayRecovery;
                    if (!rentalSession_.state().pending) disarmExitHandling();
                }
            }
            if (operation == VkOperation::Login || operation == VkOperation::Verify) state.loginActive = false;
            if (operation == VkOperation::Enqueue || operation == VkOperation::Launch) {
                state.launchIntent = state.session.pending.has_value();
                state.stopping = state.launchIntent;
                state.stopAttempted = false;
                screen_ = state.launchIntent ? Screen::VkPlayRecovery : Screen::VkPlayDetail;
                if (!state.launchIntent) disarmExitHandling();
            }
            if (operation == VkOperation::Stop) {
                state.stopAttempted = true;
                if (!rentalSession_.state().pending) disarmExitHandling();
            }
            if (operation == VkOperation::Restore && (state.session.pending || state.session.storageFailed) && showRestoreRecovery) {
                screen_ = Screen::VkPlayRecovery; nav_ = 3; sidebar_ = false;
            }
        } else {
            switch (operation) {
                case VkOperation::Restore:
                    if (state.session.pending && showRestoreRecovery) {
                        screen_ = Screen::VkPlayRecovery; nav_ = 3; sidebar_ = false;
                    } else if (!state.session.pending && screen_ == Screen::VkPlayRecovery &&
                        !rentalSession_.state().pending && !player_.snapshot().ownsRental) screen_ = Screen::VkPlay;
                    if (screen_ == Screen::VkPlay && !state.catalogLoaded) loadVkCatalog();
                    break;
                case VkOperation::Catalog:
                    state.catalog = std::move(result.page); state.selected = 0; state.catalogLoaded = true;
                    if (state.catalog.skippedItems) diagnostic("VK Play catalog skipped entries: " + std::to_string(state.catalog.skippedItems));
                    break;
                case VkOperation::Detail:
                    state.game = std::move(result.game); state.launcher = 0;
                    break;
                case VkOperation::Login:
                    if (state.loginActive && screen_ == Screen::VkPlayAuth) {
                        diagnostic("VK Play login code issued");
                        state.challenge = std::move(result.challenge);
                        state.pollAt = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                    }
                    break;
                case VkOperation::Verify:
                    state.pollFailures = 0;
                    if (result.verified) {
                        diagnostic("VK Play login succeeded; credentials saved");
                        state.challenge = {}; state.loginActive = false;
                        if (screen_ == Screen::VkPlayAuth) {
                            screen_ = state.session.pending ? Screen::VkPlayRecovery :
                                state.loginReturnDetail ? Screen::VkPlayDetail : Screen::VkPlay;
                            if (screen_ == Screen::VkPlay && !state.catalogLoaded) loadVkCatalog();
                        }
                    } else state.pollAt = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                    break;
                case VkOperation::Enqueue:
                case VkOperation::Queue:
                    state.pollFailures = 0;
                    state.queue = std::move(result.queue);
                    state.pollAt = std::chrono::steady_clock::now() + std::chrono::seconds(
                        state.queue.position > 100 ? 10 : state.queue.position > 20 ? 7 : state.queue.position < 3 ? 1 : 3);
                    if (state.queue.state == fog::vkplay::QueueStatus::Failed ||
                        state.queue.state == fog::vkplay::QueueStatus::Empty) {
                        state.error = "Очередь VK Play завершена. Проверяем остановку.";
                        state.stopping = true; state.stopAttempted = false;
                    }
                    break;
                case VkOperation::Launch:
                    state.playUrl = std::move(result.launch.playUrl);
                    if (!state.stopping && appletGetFocusState() == AppletFocusState_InFocus && !exitAfterStop_) {
                        state.streaming = true;
                        selectedGameName_ = state.game.name;
                        startStream({fog::ProviderId::VkPlay,std::to_string(result.launch.launcherId)},false);
                    } else state.stopping = true;
                    break;
                case VkOperation::Stop:
                    state.launchIntent = false; state.stopping = false; state.stopAttempted = false;
                    state.streaming = false; state.playUrl.clear(); state.queue = {}; state.stopReceipt.reset();
                    if (player_.snapshot().provider == fog::ProviderId::VkPlay && player_.snapshot().ownsRental) closeStream();
                    if (!rentalSession_.state().pending) disarmExitHandling();
                    if (vkPlayScreen() && !rentalSession_.state().pending &&
                        (!player_.snapshot().ownsRental || player_.snapshot().provider == fog::ProviderId::VkPlay)) {
                        screen_ = Screen::VkPlay;
                        if (!state.catalogLoaded) loadVkCatalog();
                    }
                    state.message = "Сессия VK Play остановлена.";
                    break;
                case VkOperation::Forget:
                    screen_ = Screen::VkPlay; state.message = "Вы вышли из VK Play."; break;
                case VkOperation::ForgetPending:
                    state.initialized = true; state.confirmForgetPending = false; state.stopReceipt.reset();
                    state.launchIntent = false; state.stopping = false; state.stopAttempted = false;
                    if (vkPlayScreen() && !rentalSession_.state().pending && !player_.snapshot().ownsRental)
                        screen_ = Screen::VkPlay;
                    state.message = "Локальная запись удалена. Проверьте сессию в официальном VK Play.";
                    if (screen_ == Screen::VkPlay && !state.catalogLoaded) loadVkCatalog();
                    break;
                case VkOperation::Refresh: break;
            }
        }
    }
    if (state.work.valid()) return;
    if (state.stopping && state.pending() && !state.stopAttempted &&
        !state.loginActive && screen_ != Screen::VkPlayAuth) { stopVkPlay(); return; }
    const auto now = std::chrono::steady_clock::now();
    if (state.loginActive && screen_ == Screen::VkPlayAuth && !state.challenge.token.empty()) {
        if (vkNowMs() >= state.challenge.expiresAtMs) {
            state.loginActive = false; state.challenge = {};
            state.error = "Код истёк. Нажмите A, чтобы получить новый.";
        } else if (now >= state.pollAt) {
            const auto challenge = state.challenge;
            startVkWork(VkOperation::Verify,[challenge](auto& api, auto& result) { result.verified = api.pollLogin(challenge); });
        }
    } else if (screen_ == Screen::VkPlayQueue && state.launchIntent && !state.stopping) {
        if (state.queue.state == fog::vkplay::QueueStatus::Ready && state.session.pending) {
            const auto pending = *state.session.pending;
            startVkWork(VkOperation::Launch,[pending](auto& api, auto& result) {
                result.launch = api.launch(pending.launcherId,pending.gameName);
            });
        } else if (now >= state.pollAt) {
            startVkWork(VkOperation::Queue,[](auto& api, auto& result) { result.queue = api.queue(); });
        }
    } else if (!state.initialized && now >= state.refreshAt) {
        startVkWork(VkOperation::Restore,[](auto& api, auto&) { api.restore(); });
    } else if (state.session.authenticated && now >= state.refreshAt &&
            vkNowMs() >= state.session.accessExpiresAtMs - 300000) {
        startVkWork(VkOperation::Refresh,[](auto& api, auto&) { api.refresh(); });
    }
}

void ApplicationController::inputVkPlay(u64 keys) {
    if (!vkPlay_) return;
    auto& state = *vkPlay_;
    if (screen_ == Screen::VkPlayQueue) {
        if (keys & HidNpadButton_B) { state.stopAttempted = false; stopVkPlay(); }
        return;
    }
    if (screen_ == Screen::VkPlayRecovery) {
        const bool canForget = !state.streaming && !state.work.valid() &&
            (!state.launchIntent || state.stopAttempted);
        if (state.confirmForgetPending) {
            if (keys & HidNpadButton_B) state.confirmForgetPending = false;
            else if ((keys & HidNpadButton_A) && canForget)
                startVkWork(VkOperation::ForgetPending,[](auto& api, auto&) { api.forgetPending(); });
        } else if ((keys & HidNpadButton_X) && canForget) state.confirmForgetPending = true;
        else if (keys & HidNpadButton_Y) loginVkPlay();
        else if ((keys & HidNpadButton_A) && !state.work.valid()) {
            const bool confirmed = state.stopReceipt && state.stopReceipt->generation == state.streamGeneration &&
                state.stopReceipt->outcome() == fog::vkplay::StopOutcome::Confirmed;
            if (state.session.storageFailed && !confirmed) startVkWork(VkOperation::Restore,[](auto& api, auto&) { api.restore(); });
            else { state.stopAttempted = false; stopVkPlay(); }
        }
        else if ((keys & HidNpadButton_B) && !state.streaming &&
                (!state.launchIntent || state.stopAttempted || state.stopping)) {
            // Leaving recovery dismisses its modal while its durable record and
            // any already-dispatched stop request remain available for retry.
            screen_ = Screen::VkPlay;
            sidebar_ = true;
        }
        return;
    }
    if (screen_ == Screen::VkPlayAuth) {
        if (keys & HidNpadButton_B) {
            state.loginActive = false; state.challenge = {};
            screen_ = state.session.pending ? Screen::VkPlayRecovery :
                state.loginReturnDetail ? Screen::VkPlayDetail : Screen::VkPlay;
        } else if ((keys & HidNpadButton_A) && !state.loginActive && !state.work.valid()) loginVkPlay();
        return;
    }
    if (screen_ == Screen::VkPlayLogout) {
        if (keys & HidNpadButton_B) screen_ = Screen::VkPlay;
        else if ((keys & HidNpadButton_A) && !state.work.valid())
            startVkWork(VkOperation::Forget,[](auto& api, auto&) { api.forget(); });
        return;
    }
    if (keys & HidNpadButton_B) {
        if (screen_ == Screen::VkPlayDetail) screen_ = Screen::VkPlay;
        else sidebar_ = true;
        return;
    }
    if (state.work.valid()) return;
    if (keys & HidNpadButton_Y) {
        if (!state.session.authenticated) loginVkPlay();
        else if (!state.pending()) screen_ = Screen::VkPlayLogout;
        return;
    }
    if (screen_ == Screen::VkPlayDetail) {
        if ((keys & (HidNpadButton_Up | HidNpadButton_StickLUp)) && state.launcher) --state.launcher;
        if ((keys & (HidNpadButton_Down | HidNpadButton_StickLDown)) && state.launcher+1 < state.game.launchers.size()) ++state.launcher;
        if (keys & HidNpadButton_A) launchVkPlay();
        return;
    }
    const auto count = state.catalog.items.size();
    if (keys & HidNpadButton_X) {
        const auto query = keyboard("Поиск в VK Play",state.search,120);
        if (query) { state.search = *query; loadVkCatalog(); }
    } else if ((keys & HidNpadButton_L) && state.catalog.page > 1) loadVkCatalog(state.catalog.page-1);
    else if ((keys & HidNpadButton_R) && state.catalog.hasNext) loadVkCatalog(state.catalog.page+1);
    else if ((keys & HidNpadButton_A) && count) {
        state.game = state.catalog.items.at(state.selected); state.launcher = 0;
        screen_ = Screen::VkPlayDetail;
        const auto id = state.game.id;
        startVkWork(VkOperation::Detail,[id](auto& api, auto& result) { result.game = api.game(id); });
    } else if ((keys & HidNpadButton_A) && !count) loadVkCatalog();
    else if (count) {
        if (keys & (HidNpadButton_Left | HidNpadButton_StickLLeft)) {
            if (state.selected % 4) --state.selected; else sidebar_ = true;
        }
        if ((keys & (HidNpadButton_Right | HidNpadButton_StickLRight)) && state.selected%4 < 3 && state.selected+1 < count) ++state.selected;
        if ((keys & (HidNpadButton_Up | HidNpadButton_StickLUp)) && state.selected >= 4) state.selected -= 4;
        if ((keys & (HidNpadButton_Down | HidNpadButton_StickLDown)) && (state.selected/4+1)*4 < count)
            state.selected = std::min(state.selected+4,count-1);
    }
}

void ApplicationController::drawVkPlay() {
    if (!vkPlay_) return;
    const auto& state = *vkPlay_;
    const auto area = ui_.content();
    if (screen_ == Screen::VkPlayAuth) {
        ui_.panel({area.x,145,area.w,390});
        ui_.text("Вход в VK Play",area.x+24,170,area.w-48,white,true);
        ui_.text("На телефоне или компьютере откройте",area.x+24,232,area.w-48,muted);
        ui_.text("cloud.vkplay.ru/tv",area.x+24,275,area.w-48,accent,true);
        ui_.text("Войдите в свой аккаунт и введите код:",area.x+24,338,area.w-48,muted);
        ui_.text(state.challenge.code.empty() ? "Получаем код…" : state.challenge.code,area.x+24,390,area.w-48,white,true);
        ui_.text("После подтверждения вход завершится автоматически.",area.x+24,475,area.w-48,muted);
    } else if (screen_ == Screen::VkPlayRecovery) {
        if (state.confirmForgetPending) {
            ui_.dialog({"Забыть локальную запись VK Play?",
                "Это удалит запись только с консоли. Удалённая сессия может продолжать работать и оплачиваться. Проверьте и завершите её в официальном VK Play.",
                "Забыть запись", "Назад",true,true});
        } else ui_.dialog({state.session.storageFailed ? "Не удалось прочитать данные VK Play" : "Незавершённая сессия VK Play",
            state.stopping && !state.stopAttempted ? "Завершаем соединение VK Play. B — вернуться в меню." :
            state.work.valid() ? "Проверяем VK Play. Дождитесь ответа сервера." :
            state.session.storageFailed ? "A — прочитать повторно; X — сбросить локальные данные с подтверждением. МТС и FogHub доступны через меню." :
            "Остановка не подтверждена. Сессия может продолжать работать и оплачиваться. A — повторить; Y — войти заново; X — забыть локальную запись с подтверждением. Проверьте сессию в официальном VK Play.",
            state.session.storageFailed ? "Повторить" : "Остановить", "Меню",true,true});
    } else if (screen_ == Screen::VkPlayQueue) {
        ui_.dialog({"VK Play · " + state.game.name,
            state.queue.state == fog::vkplay::QueueStatus::Ready ? "Сервер готов. Запускаем сессию…" :
            state.queue.savingPreviousGame() ? "VK Play сохраняет предыдущую игру. Ожидаем завершения. B — отменить запуск." :
            state.queue.position > 0 ? "Ожидаем свободный сервер. Место в очереди: " + std::to_string(state.queue.position) :
            state.queue.status.empty() ? "Проверяем очередь. B — отменить запуск." :
            "Проверяем место в очереди. B — отменить запуск.","Ожидание", "Отменить"});
    } else if (screen_ == Screen::VkPlayLogout) {
        ui_.dialog({"Выйти из VK Play?","Сохранённые токены будут удалены с этой консоли.","Выйти","Назад",true,true});
    } else if (screen_ == Screen::VkPlayDetail) {
        ui_.text(state.game.name,area.x,145,area.w,white,true);
        ui_.text(state.game.description,area.x,200,area.w,muted,false,3);
        ui_.text(!state.game.webRtcAvailable ? "Подключение со Switch недоступно для этой игры." :
            state.game.supportsGamepad ? "Поддерживается геймпад. Запуск по вашему тарифу VK Play." :
            "Геймпад не заявлен. Доступны клавиатура и мышь. Запуск по вашему тарифу VK Play.",area.x,285,area.w,muted,false,2);
        const auto first = state.launcher < 4 ? 0 : state.launcher-3;
        if (state.game.launchers.empty()) ui_.text("Нет доступных вариантов запуска",area.x,370,area.w,muted);
        for (std::size_t i=first;i<state.game.launchers.size() && i<first+4;++i) {
            const auto& launcher = state.game.launchers[i];
            const bool disabled = !state.game.webRtcAvailable || state.game.maintenance || launcher.maintenance;
            ui_.button((disabled ? "Недоступно · " : "Запустить · ") + launcher.name,
                {area.x,355+static_cast<int>(i-first)*62,area.w,52},i==state.launcher,!disabled && !state.work.valid());
        }
    } else {
        ui_.text(state.search.empty() ? "Игры, лаунчеры и виртуальный ПК" : "Поиск: " + state.search,
            area.x,112,area.w,muted);
        std::vector<fog::ui::GameCard> cards;
        const auto first = state.selected < 8 ? 0 : (state.selected/4-1)*4;
        for (auto index=first;index<state.catalog.items.size() && index<first+8;++index) {
            const auto& item = state.catalog.items[index];
            artwork_.request(item.picture);
            cards.push_back({item.name,"",!item.webRtcAvailable ? "Недоступно на Switch" :
                item.maintenance ? "Обслуживание" : "",artwork_.get(item.picture)});
        }
        if (!cards.empty()) ui_.games(cards,sidebar_ ? cards.size() : state.selected-first,0,"",145);
        else ui_.empty(state.work.valid() ? "Загружаем каталог VK Play…" : "Игры не найдены",
            "X — поиск; A — загрузить повторно; Y — аккаунт.");
        ui_.text("Страница " + std::to_string(state.catalog.page) + " · Игр: " + std::to_string(state.catalog.count),
            area.x,628,area.w,muted);
    }
}

void ApplicationController::shutdownVkPlay() noexcept {
    if (!vkPlay_ || vkPlay_->shutdown) return;
    auto& state = *vkPlay_;
    state.shutdown = true; state.loginActive = false;
    // A pending intent is deliberately kept on disk on forced OS exit.
    state.api->cancel();
    if (state.work.valid()) state.work.wait();
}
}
