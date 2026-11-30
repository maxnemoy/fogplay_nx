"""Offscreen host preview of the actual VK drawing method; no device or network."""
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'src/features/vkplay/presentation/vk_play_controller.cpp').read_text()
at = source.index('void ApplicationController::drawVkPlay()')
brace = source.index('{', at)
depth, end = 1, brace + 1
while depth:
    depth += (source[end] == '{') - (source[end] == '}')
    end += 1
method = source[at:end]
code = r'''
#include "app/presentation/ui.hpp"
#include "features/vkplay/presentation/vk_play_state.hpp"
#include <SDL_image.h>
#include <filesystem>
#include <iostream>
#include <stdexcept>
constexpr SDL_Color white{234,238,245,255},muted{163,178,200,255},accent{107,216,190,255};
enum class Screen {VkPlay,VkPlayDetail,VkPlayAuth,VkPlayQueue,VkPlayRecovery,VkPlayLogout};
struct ApplicationController {
    std::unique_ptr<fogplay::VkPlayState> vkPlay_=std::make_unique<fogplay::VkPlayState>();
    fog::ui::Ui ui_;
    bool sidebar_=false;
    Screen screen_=Screen::VkPlay;
    struct Artwork {void request(const std::string&){}SDL_Texture* get(const std::string&){return nullptr;}} artwork_;
    ApplicationController(SDL_Renderer* r,TTF_Font* f,TTF_Font* t):ui_(r,f,t){}
    void drawVkPlay();
};
'''+method+r'''
int main(int argc,char** argv) {
    if(argc!=2)return 2;
    std::filesystem::create_directories(argv[1]);
    if(SDL_Init(0)||TTF_Init())throw std::runtime_error(SDL_GetError());
    auto* surface=SDL_CreateRGBSurfaceWithFormat(0,1280,720,32,SDL_PIXELFORMAT_RGBA32);
    auto* renderer=SDL_CreateSoftwareRenderer(surface);
    auto* font=TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",22);
    auto* title=TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",30);
    if(!surface||!renderer||!font||!title)throw std::runtime_error("Preview initialization failed");
    {
        ApplicationController app(renderer,font,title);
        const char* names[]{"Лаунчер Steam","Все лаунчеры","Виртуальный компьютер","Cyberpunk 2077",
            "Baldur's Gate 3","Dota 2","Hogwarts Legacy","Forza Horizon 5"};
        for(const auto* name:names){fog::vkplay::Game game;game.name=name;app.vkPlay_->catalog.items.push_back(game);}
        app.vkPlay_->catalog.count=348;
        fog::ui::Chrome chrome;chrome.section=fog::ui::Section::VkPlay;chrome.title="VK PLAY";chrome.account="Профиль";
        chrome.subtitle="Вход выполнен";chrome.hints="A — карточка · X — поиск · L/R — страницы · Y — аккаунт · B — меню";
        chrome.sidebarExpanded=chrome.sidebarFocused=app.sidebar_=true;
        app.ui_.frame(chrome);app.drawVkPlay();
        app.ui_.status("ДЕМО ВЁРСТКИ: обложки и сеть отключены.");
        SDL_RenderPresent(renderer);
        if(IMG_SavePNG(surface,(std::string(argv[1])+"/vkplay-menu.png").c_str()))throw std::runtime_error(IMG_GetError());
        app.sidebar_=chrome.sidebarExpanded=chrome.sidebarFocused=false;
        app.screen_=Screen::VkPlayAuth;app.vkPlay_->challenge.code="12345678";
        chrome.subtitle="Вход по коду с телефона";chrome.hints="A — новый код · B — назад";
        app.ui_.frame(chrome);app.drawVkPlay();app.ui_.status("ДЕМО ВЁРСТКИ: код недействителен.");SDL_RenderPresent(renderer);
        if(IMG_SavePNG(surface,(std::string(argv[1])+"/vkplay-login.png").c_str()))throw std::runtime_error(IMG_GetError());
        app.screen_=Screen::VkPlayRecovery;app.vkPlay_->confirmForgetPending=true;
        chrome.subtitle="Восстановление сессии";chrome.hints="A — забыть запись · B — назад";
        app.ui_.frame(chrome);app.drawVkPlay();SDL_RenderPresent(renderer);
        if(IMG_SavePNG(surface,(std::string(argv[1])+"/vkplay-forget-confirm.png").c_str()))throw std::runtime_error(IMG_GetError());
        app.vkPlay_->confirmForgetPending=false;
        chrome.hints="A — остановить · Y — войти · X — забыть запись · B — меню";
        app.ui_.frame(chrome);app.drawVkPlay();SDL_RenderPresent(renderer);
        if(IMG_SavePNG(surface,(std::string(argv[1])+"/vkplay-recovery.png").c_str()))throw std::runtime_error(IMG_GetError());
        app.vkPlay_->confirmForgetPending=false;app.vkPlay_->session.storageFailed=true;
        chrome.hints="A — прочитать повторно · X — сбросить данные · B — меню";
        app.ui_.frame(chrome);app.drawVkPlay();SDL_RenderPresent(renderer);
        if(IMG_SavePNG(surface,(std::string(argv[1])+"/vkplay-storage-recovery.png").c_str()))throw std::runtime_error(IMG_GetError());
        app.screen_=Screen::VkPlayDetail;app.vkPlay_->game.name="Лаунчер Steam";
        app.vkPlay_->game.launchers.push_back({237,"Steam","steam",false});
        app.vkPlay_->game.description="Запускайте игры из своей библиотеки Steam.";
        chrome.subtitle="Вход выполнен";chrome.hints="A — подтвердить запуск · ↑/↓ — лаунчер · B — назад";
        app.ui_.frame(chrome);app.drawVkPlay();SDL_RenderPresent(renderer);
        if(IMG_SavePNG(surface,(std::string(argv[1])+"/vkplay-detail.png").c_str()))throw std::runtime_error(IMG_GetError());
    }
    TTF_CloseFont(title);TTF_CloseFont(font);SDL_DestroyRenderer(renderer);SDL_FreeSurface(surface);TTF_Quit();SDL_Quit();
    std::cout<<"Actual VK drawing preview saved (synthetic data, host renderer)\n";
}
'''
output = Path(sys.argv[1]) if len(sys.argv) > 1 else root / 'work/vk-ui-preview'
with tempfile.TemporaryDirectory(prefix='vk-ui-preview-') as directory:
    path = Path(directory)
    (path / 'preview.cpp').write_text(code)
    flags = subprocess.check_output(['pkg-config', '--cflags', '--libs', 'SDL2_image', 'SDL2_ttf', 'sdl2'], text=True).split()
    subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread', '-I'+str(root/'src'),
        str(path/'preview.cpp'), str(root/'src/app/presentation/ui.cpp'), *flags, '-o', str(path/'preview')], check=True)
    subprocess.run([str(path/'preview'), str(output)], cwd=root, check=True, timeout=20)
