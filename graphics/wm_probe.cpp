/*
 * Copyright (c) 2026 Harmony-Oneir
 * SPDX-License-Identifier: Apache-2.0
 *
 * wm_probe — проверка оконной подсистемы (window_manager) клиентом.
 *
 * Идёт снизу вверх: службы экранов (DisplayManager / ScreenManager, SA 4607), связь с RS,
 * службы окон (WindowManager, SA 4606), затем настоящее окно (Window::Create): показ, отрисовка,
 * перемещение, размер, фокус, скрытие, удаление. Результат отрисовки проверяется снимком экрана
 * DisplayManager::GetScreenshot.
 *
 *   wm_probe                — все тесты
 *   wm_probe <тест> ...     — выбранные: display screens rsmatch dlistener wminfo flistener window
 *   wm_probe -h             — список
 *
 * Опции:  --hold <с>   сколько держать окно на экране на каждом шаге (по умолчанию 1)
 *         --type <t>   тип окна для теста window: float (по умолчанию), sysfloat, toast, appcomp
 *         --no-capture не делать снимков экрана
 *
 * В режиме SceneBoard (window_manager_use_sceneboard = true) SA 4606 публикуется только после того,
 * как SceneBoard передаст посреднику (MockSessionManagerService) свой SessionManagerService; посредник
 * при этом ставит параметр bootevent.wms.ready = true. Пока его нет, тесты wminfo, flistener и window
 * помечаются SKIP («ещё не готово»), а не FAIL. --force — выполнять их всё равно.
 */

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "display_manager.h"
#include "dm_common.h"
#include "parameters.h"
#include "pixel_map.h"
#include "screen_manager.h"
#include "transaction/rs_interfaces.h"
#include "transaction/rs_transaction.h"
#include "ui/rs_surface_node.h"
#include "window.h"
#include "window_manager.h"
#include "window_option.h"
#include "wm_common.h"

using namespace OHOS;
using namespace OHOS::Rosen;
using Clock = std::chrono::steady_clock;

namespace {
// В OHOS есть свой WMError (graphic_common.h: using WMError = GSError), а окна используют
// OHOS::Rosen::WMError (wm_common.h). Из-за двух using namespace имя неоднозначно — уточняем.
using WMError = OHOS::Rosen::WMError;

// ----------------------------------------------------------------------------- общий контекст
struct Ctx {
    int holdSec = 1;
    bool capture = true;
    std::string winType = "float";
    bool force = false;     // выполнять тесты окон, даже если оконная подсистема не готова
    DisplayId display = DISPLAY_ID_INVALID;
    int width = 0;
    int height = 0;
};
Ctx g;

struct Result {
    std::string name;
    bool ok;
    std::string note;
    bool skip = false;
};
std::vector<Result> g_results;

void Report(const std::string &name, bool ok, const std::string &note = "")
{
    g_results.push_back({name, ok, note, false});
    printf("  [%s] %s%s%s\n", ok ? " OK " : "FAIL", name.c_str(), note.empty() ? "" : " — ", note.c_str());
    fflush(stdout);
}

// проверка не выполнялась: условие для неё ещё не выполнено (это не ошибка)
void Skip(const std::string &name, const std::string &note)
{
    g_results.push_back({name, true, note, true});
    printf("  [SKIP] %s — %s\n", name.c_str(), note.c_str());
    fflush(stdout);
}

void Info(const std::string &text)
{
    printf("         %s\n", text.c_str());
    fflush(stdout);
}

double MsSince(Clock::time_point t0)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

void Hold()
{
    sleep(static_cast<unsigned>(g.holdSec));
}

void Flush()
{
    RSTransaction::FlushImplicitTransaction();
}

uint32_t Argb(uint8_t a, uint8_t r, uint8_t gg, uint8_t b)
{
    return (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(gg) << 8) | b;
}

// Оконная подсистема готова, когда посредник опубликовал SA 4606 (в режиме SceneBoard — после запуска
// SceneBoard). Тогда MockSessionManagerService ставит bootevent.wms.ready = true.
bool WmsReady()
{
    return OHOS::system::GetParameter("bootevent.wms.ready", "false") == "true";
}

const char *WMS_NOT_READY =
    "bootevent.wms.ready != true: SA 4606 не опубликована (режим SceneBoard: SceneBoard не запущен)";

// true — тест надо пропустить
bool SkipIfWmsNotReady(const std::string &name)
{
    if (WmsReady() || g.force) {
        return false;
    }
    Skip(name, WMS_NOT_READY);
    return true;
}

std::string WmErr(WMError e)
{
    return "WMError " + std::to_string(static_cast<int>(e));
}

std::string DmErr(DMError e)
{
    return "DMError " + std::to_string(static_cast<int>(e));
}

// ----------------------------------------------------------------------------- снимок экрана
struct Rgba {
    int r, g, b, a;
};

std::string g_captureError;

std::shared_ptr<Media::PixelMap> Capture(double *latencyMs = nullptr)
{
    g_captureError.clear();
    if (!g.capture) {
        return nullptr;
    }
    usleep(200 * 1000); // дать RS отрисовать последний кадр
    auto t0 = Clock::now();
    // Снимок через службу экранов: проверяет и DMS (4607), и связку DMS -> RS.
    // Требует права ohos.permission.CAPTURE_SCREEN у вызывающего; от shell может быть отказ.
    DmErrorCode code = DmErrorCode::DM_OK;
    auto pm = DisplayManager::GetInstance().GetScreenshot(g.display, &code);
    if (latencyMs) {
        *latencyMs = MsSince(t0);
    }
    if (!pm) {
        g_captureError = "GetScreenshot вернул пустой снимок, DmErrorCode " +
                         std::to_string(static_cast<int>(code)) + " (права CAPTURE_SCREEN? RS рисует экран?)";
    }
    return pm;
}

bool PixelAt(const std::shared_ptr<Media::PixelMap> &pm, int x, int y, Rgba &out)
{
    if (!pm || x < 0 || y < 0) {
        return false;
    }
    int px = x * pm->GetWidth() / std::max(1, g.width);
    int py = y * pm->GetHeight() / std::max(1, g.height);
    if (px >= pm->GetWidth() || py >= pm->GetHeight()) {
        return false;
    }
    const uint8_t *p = pm->GetPixels() + py * pm->GetRowBytes() + px * 4;
    if (pm->GetPixelFormat() == Media::PixelFormat::BGRA_8888) {
        out = {p[2], p[1], p[0], p[3]};
    } else {
        out = {p[0], p[1], p[2], p[3]};
    }
    return true;
}

bool Near(const Rgba &c, int r, int gg, int b, int tol = 24)
{
    return std::abs(c.r - r) <= tol && std::abs(c.g - gg) <= tol && std::abs(c.b - b) <= tol;
}

std::string Str(const Rgba &c)
{
    char buf[48];
    snprintf(buf, sizeof(buf), "(%d,%d,%d)", c.r, c.g, c.b);
    return buf;
}

void CheckPixel(const std::string &name, const std::shared_ptr<Media::PixelMap> &pm, int x, int y,
                int r, int gg, int b)
{
    if (!g.capture) {
        Report(name, true, "без снимка — проверьте глазами");
        return;
    }
    if (!pm) {
        Report(name, false, "снимок не получен: " + g_captureError);
        return;
    }
    Rgba c {};
    if (!PixelAt(pm, x, y, c)) {
        Report(name, false, "точка (" + std::to_string(x) + "," + std::to_string(y) + ") вне снимка " +
               std::to_string(pm->GetWidth()) + "x" + std::to_string(pm->GetHeight()));
        return;
    }
    char want[48];
    snprintf(want, sizeof(want), "(%d,%d,%d)", r, gg, b);
    Report(name, Near(c, r, gg, b), "в (" + std::to_string(x) + "," + std::to_string(y) + ") " + Str(c) +
           ", ожидалось " + want);
}

// ----------------------------------------------------------------------------- тесты: экраны
void TestDisplay()
{
    auto &dm = DisplayManager::GetInstance();
    auto t0 = Clock::now();
    DisplayId id = dm.GetDefaultDisplayId();
    double ms = MsSince(t0);
    Report("экран по умолчанию (DMS отвечает)", id != DISPLAY_ID_INVALID,
           "id " + std::to_string(id) + ", " + std::to_string(static_cast<int>(ms)) + " мс");
    if (id == DISPLAY_ID_INVALID) {
        Info("нет DisplayManagerService (4607)? проверьте hidumper -ls и foundation.json");
        return;
    }
    g.display = id;

    auto ids = dm.GetAllDisplayIds();
    Report("список экранов", !ids.empty(), std::to_string(ids.size()) + " шт.");

    auto d = dm.GetDefaultDisplay();
    if (!d) {
        Report("описание экрана по умолчанию", false, "GetDefaultDisplay вернул nullptr");
        return;
    }
    g.width = d->GetWidth();
    g.height = d->GetHeight();
    char buf[200];
    snprintf(buf, sizeof(buf), "%dx%d, %u Гц, dpi %.0f, поворот %d, экран RS %llu", d->GetWidth(), d->GetHeight(),
             d->GetRefreshRate(), static_cast<double>(d->GetDpi()), static_cast<int>(d->GetRotation()),
             static_cast<unsigned long long>(d->GetScreenId()));
    Report("размеры экрана заданы", d->GetWidth() > 0 && d->GetHeight() > 0, buf);
    Report("частота обновления задана", d->GetRefreshRate() > 0, std::to_string(d->GetRefreshRate()) + " Гц");

    auto state = dm.GetDisplayState(id);
    Report("состояние экрана", true, "DisplayState " + std::to_string(static_cast<int>(state)));
    Info(std::string("складной: ") + (dm.IsFoldable() ? "да" : "нет"));
}

void TestScreens()
{
    std::vector<sptr<Screen>> screens;
    auto err = ScreenManager::GetInstance().GetAllScreens(screens);
    Report("ScreenManager::GetAllScreens", err == DMError::DM_OK && !screens.empty(),
           DmErr(err) + ", экранов: " + std::to_string(screens.size()));
    for (auto &s : screens) {
        if (!s) {
            continue;
        }
        auto modes = s->GetSupportedModes();
        printf("         экран %llu «%s»: режимов %zu, активный %u\n", static_cast<unsigned long long>(s->GetId()),
               s->GetName().c_str(), modes.size(), s->GetModeId());
        for (size_t i = 0; i < modes.size() && i < 8; i++) {
            if (modes[i]) {
                printf("           [%zu] %ux%u @ %u Гц\n", i, modes[i]->width_, modes[i]->height_,
                       modes[i]->refreshRate_);
            }
        }
        Report("у экрана " + std::to_string(s->GetId()) + " есть режимы", !modes.empty());
    }
}

void TestRsMatch()
{
    // DMS получает экраны от RS: размеры должны совпадать с активным режимом экрана в RS
    auto &rs = RSInterfaces::GetInstance();
    ScreenId sid = rs.GetDefaultScreenId();
    Report("RS отвечает (экран по умолчанию)", sid != INVALID_SCREEN_ID, "screen " + std::to_string(sid));
    if (sid == INVALID_SCREEN_ID) {
        return;
    }
    auto mode = rs.GetScreenActiveMode(sid);
    int rw = mode.GetScreenWidth();
    int rh = mode.GetScreenHeight();
    auto d = DisplayManager::GetInstance().GetDefaultDisplay();
    if (!d) {
        Report("сравнение DMS и RS", false, "нет экрана в DMS");
        return;
    }
    bool same = (rw == d->GetWidth() && rh == d->GetHeight()) || (rw == d->GetHeight() && rh == d->GetWidth());
    Report("размеры в DMS и RS совпадают", same,
           "RS " + std::to_string(rw) + "x" + std::to_string(rh) + ", DMS " + std::to_string(d->GetWidth()) + "x" +
           std::to_string(d->GetHeight()));
    auto pw = rs.GetScreenPowerStatus(sid);
    Report("питание экрана в RS", true, "ScreenPowerStatus " + std::to_string(static_cast<int>(pw)) +
           " (0 — включён)");
}

class DisplayListener : public DisplayManager::IDisplayListener {
public:
    void OnCreate(DisplayId id) override { events++; printf("         событие: экран %llu создан\n", (unsigned long long)id); }
    void OnDestroy(DisplayId id) override { events++; printf("         событие: экран %llu удалён\n", (unsigned long long)id); }
    void OnChange(DisplayId id) override { events++; printf("         событие: экран %llu изменён\n", (unsigned long long)id); }
    std::atomic<int> events {0};
};

void TestDisplayListener()
{
    sptr<DisplayListener> l = new DisplayListener();
    auto &dm = DisplayManager::GetInstance();
    auto err = dm.RegisterDisplayListener(l);
    Report("подписка на события экранов", err == DMError::DM_OK, DmErr(err));
    sleep(1);
    Info("событий за 1 с: " + std::to_string(l->events.load()) + " (без смены режима их может не быть)");
    err = dm.UnregisterDisplayListener(l);
    Report("отписка от событий экранов", err == DMError::DM_OK, DmErr(err));
}

// ----------------------------------------------------------------------------- тесты: окна
void TestWmInfo()
{
    if (SkipIfWmsNotReady("WindowManager: видимые окна и окна спец. возможностей")) {
        return;
    }
    auto &wm = WindowManager::GetInstance();
    std::vector<sptr<WindowVisibilityInfo>> vis;
    auto t0 = Clock::now();
    auto err = wm.GetVisibilityWindowInfo(vis);
    Report("WindowManager::GetVisibilityWindowInfo (WMS отвечает)", err == WMError::WM_OK,
           WmErr(err) + ", видимых окон: " + std::to_string(vis.size()) + ", " +
           std::to_string(static_cast<int>(MsSince(t0))) + " мс");
    std::vector<sptr<AccessibilityWindowInfo>> acc;
    err = wm.GetAccessibilityWindowInfo(acc);
    Report("WindowManager::GetAccessibilityWindowInfo", err == WMError::WM_OK,
           WmErr(err) + ", окон: " + std::to_string(acc.size()));
}

class FocusListener : public IFocusChangedListener {
public:
    void OnFocused(const sptr<FocusChangeInfo> &info) override
    {
        focused++;
        if (info) {
            lastFocused = info->windowId_;
        }
    }
    void OnUnfocused(const sptr<FocusChangeInfo> &) override { unfocused++; }
    std::atomic<int> focused {0};
    std::atomic<int> unfocused {0};
    std::atomic<uint32_t> lastFocused {0};
};
sptr<FocusListener> g_focus;

void TestFocusListener()
{
    if (SkipIfWmsNotReady("подписка на смену фокуса")) {
        return;
    }
    g_focus = new FocusListener();
    auto err = WindowManager::GetInstance().RegisterFocusChangedListener(g_focus);
    Report("подписка на смену фокуса", err == WMError::WM_OK, WmErr(err));
}

WindowType ParseType(const std::string &t)
{
    if (t == "sysfloat") {
        return WindowType::WINDOW_TYPE_SYSTEM_FLOAT;
    }
    if (t == "toast") {
        return WindowType::WINDOW_TYPE_TOAST;
    }
    if (t == "appcomp") {
        return WindowType::WINDOW_TYPE_APP_COMPONENT;
    }
    return WindowType::WINDOW_TYPE_FLOAT;
}

void TestWindow()
{
    if (SkipIfWmsNotReady("полный цикл окна (Create/Show/Move/Resize/Focus/Hide/Destroy)")) {
        return;
    }
    if (g.width <= 0 || g.height <= 0) {
        auto d = DisplayManager::GetInstance().GetDefaultDisplay();
        if (d) {
            g.width = d->GetWidth();
            g.height = d->GetHeight();
            g.display = d->GetId();
        }
    }
    if (g.width <= 0) {
        g.width = 1920;
        g.height = 1080;
    }
    const int x0 = g.width / 8;
    const int y0 = g.height / 8;
    const int w0 = g.width / 3;
    const int h0 = g.height / 3;

    // 1. создание
    sptr<WindowOption> opt = new WindowOption();
    opt->SetWindowType(ParseType(g.winType));
    opt->SetWindowMode(WindowMode::WINDOW_MODE_FLOATING);
    opt->SetWindowRect({x0, y0, static_cast<uint32_t>(w0), static_cast<uint32_t>(h0)});
    opt->SetFocusable(true);
    opt->SetTouchable(true);
    WMError err = WMError::WM_OK;
    auto t0 = Clock::now();
    sptr<Window> win = Window::Create("wm_probe_window", opt, nullptr, err);
    double ms = MsSince(t0);
    Report("Window::Create (тип " + g.winType + ")", win != nullptr && err == WMError::WM_OK,
           WmErr(err) + ", " + std::to_string(static_cast<int>(ms)) + " мс");
    if (!win) {
        Info("в режиме SceneBoard окна создаёт SceneBoard: без его HAP это ожидаемая ошибка");
        Info("в классическом режиме: проверьте WMS (4606) и права на тип окна (--type)");
        return;
    }
    Info("id окна " + std::to_string(win->GetWindowId()));

    auto node = win->GetSurfaceNode();
    Report("у окна есть узел RS (RSSurfaceNode)", node != nullptr);

    // 2. показ и отрисовка: фон узла окна — ярко-зелёный
    if (node) {
        node->SetBackgroundColor(Argb(255, 40, 200, 60));
        Flush();
    }
    err = win->Show();
    Report("Window::Show", err == WMError::WM_OK, WmErr(err));
    Flush();
    Hold();
    Report("состояние окна после Show", win->GetWindowState() == WindowState::STATE_SHOWN,
           "WindowState " + std::to_string(static_cast<int>(win->GetWindowState())));

    auto r = win->GetRect();
    Report("окно на заданном месте", r.posX_ == x0 && r.posY_ == y0,
           "rect " + std::to_string(r.posX_) + "," + std::to_string(r.posY_) + " " + std::to_string(r.width_) +
           "x" + std::to_string(r.height_));

    std::vector<sptr<WindowVisibilityInfo>> vis;
    WindowManager::GetInstance().GetVisibilityWindowInfo(vis);
    bool listed = false;
    for (auto &v : vis) {
        if (v && v->windowId_ == win->GetWindowId()) {
            listed = true;
        }
    }
    Report("окно видно в WindowManager", listed, "видимых окон: " + std::to_string(vis.size()));

    auto pm = Capture();
    CheckPixel("окно нарисовано (центр окна зелёный)", pm, r.posX_ + static_cast<int>(r.width_) / 2,
               r.posY_ + static_cast<int>(r.height_) / 2, 40, 200, 60);

    // 3. фокус
    if (g_focus) {
        int before = g_focus->focused.load();
        err = win->RequestFocus();
        usleep(300 * 1000);
        Report("Window::RequestFocus", err == WMError::WM_OK, WmErr(err));
        Report("пришло событие фокуса на окно", g_focus->focused.load() > before &&
               g_focus->lastFocused.load() == win->GetWindowId(),
               "событий: " + std::to_string(g_focus->focused.load() - before));
    }

    // 4. перемещение
    const int x1 = g.width / 2;
    const int y1 = g.height / 2;
    err = win->MoveTo(x1, y1);
    Hold();
    r = win->GetRect();
    Report("Window::MoveTo", err == WMError::WM_OK && r.posX_ == x1 && r.posY_ == y1,
           WmErr(err) + ", rect " + std::to_string(r.posX_) + "," + std::to_string(r.posY_));
    pm = Capture();
    CheckPixel("после перемещения: новое место зелёное", pm, x1 + static_cast<int>(r.width_) / 2,
               y1 + static_cast<int>(r.height_) / 2, 40, 200, 60);
    CheckPixel("после перемещения: старое место не зелёное", pm, x0 + 10, y0 + 10, 0, 0, 0);

    // 5. размер
    const uint32_t w1 = static_cast<uint32_t>(g.width / 5);
    const uint32_t h1 = static_cast<uint32_t>(g.height / 5);
    err = win->Resize(w1, h1);
    Hold();
    r = win->GetRect();
    Report("Window::Resize", err == WMError::WM_OK && r.width_ == w1 && r.height_ == h1,
           WmErr(err) + ", размер " + std::to_string(r.width_) + "x" + std::to_string(r.height_));

    // 6. смена цвета без пересоздания окна
    if (node) {
        node->SetBackgroundColor(Argb(255, 220, 40, 40));
        Flush();
        Hold();
        CheckPixel("смена содержимого окна (красный)", Capture(), r.posX_ + static_cast<int>(r.width_) / 2,
                   r.posY_ + static_cast<int>(r.height_) / 2, 220, 40, 40);
    }

    // 7. скрытие
    err = win->Hide();
    Hold();
    Report("Window::Hide", err == WMError::WM_OK && win->GetWindowState() == WindowState::STATE_HIDDEN,
           WmErr(err) + ", WindowState " + std::to_string(static_cast<int>(win->GetWindowState())));
    CheckPixel("после скрытия окна не видно", Capture(), r.posX_ + static_cast<int>(r.width_) / 2,
               r.posY_ + static_cast<int>(r.height_) / 2, 0, 0, 0);

    // 8. повторный показ и удаление
    err = win->Show();
    Report("повторный Window::Show", err == WMError::WM_OK, WmErr(err));
    Hold();
    err = win->Destroy();
    Report("Window::Destroy", err == WMError::WM_OK, WmErr(err));
    usleep(300 * 1000);
    vis.clear();
    WindowManager::GetInstance().GetVisibilityWindowInfo(vis);
    bool still = false;
    for (auto &v : vis) {
        if (v && v->windowId_ == win->GetWindowId()) {
            still = true;
        }
    }
    Report("после Destroy окна нет в списке видимых", !still);
}
} // namespace

int main(int argc, char **argv)
{
    std::map<std::string, std::function<void()>> tests = {
        {"display", TestDisplay}, {"screens", TestScreens}, {"rsmatch", TestRsMatch},
        {"dlistener", TestDisplayListener}, {"wminfo", TestWmInfo}, {"flistener", TestFocusListener},
        {"window", TestWindow},
    };
    const std::vector<std::string> order = {"display", "screens", "rsmatch", "dlistener", "wminfo",
                                            "flistener", "window"};
    std::vector<std::string> selected;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            printf("wm_probe [--hold <с>] [--type float|sysfloat|toast|appcomp] [--no-capture] [--force] "
                   "[тест ...]\nтесты:");
            for (auto &t : order) printf(" %s", t.c_str());
            printf("\n");
            return 0;
        } else if (a == "--hold" && i + 1 < argc) {
            g.holdSec = std::max(0, atoi(argv[++i]));
        } else if (a == "--type" && i + 1 < argc) {
            g.winType = argv[++i];
        } else if (a == "--no-capture") {
            g.capture = false;
        } else if (a == "--force") {
            g.force = true;
        } else if (tests.count(a)) {
            selected.push_back(a);
        } else {
            printf("неизвестный тест: %s (wm_probe -h)\n", a.c_str());
            return 2;
        }
    }
    if (selected.empty()) {
        selected = order;
    }
    // фокус проверяется внутри window — подписка нужна до него
    if (std::find(selected.begin(), selected.end(), "window") != selected.end() &&
        std::find(selected.begin(), selected.end(), "flistener") == selected.end()) {
        selected.insert(std::find(selected.begin(), selected.end(), "window"), "flistener");
    }
    printf("оконная подсистема: %s\n", WmsReady() ? "готова (bootevent.wms.ready = true)"
                                                   : "не готова — тесты окон будут SKIP (--force: выполнить)");
    for (auto &name : selected) {
        printf("== %s\n", name.c_str());
        tests[name]();
    }
    if (g_focus) {
        WindowManager::GetInstance().UnregisterFocusChangedListener(g_focus);
    }

    int fails = 0;
    int skips = 0;
    for (auto &r : g_results) {
        fails += r.ok ? 0 : 1;
        skips += r.skip ? 1 : 0;
    }
    printf("\nитого: %zu проверок, %d с ошибками, %d пропущено\n", g_results.size(), fails, skips);
    for (auto &r : g_results) {
        if (!r.ok) printf("  FAIL %s — %s\n", r.name.c_str(), r.note.c_str());
    }
    for (auto &r : g_results) {
        if (r.skip) printf("  SKIP %s — %s\n", r.name.c_str(), r.note.c_str());
    }
    return fails ? 3 : 0;
}
