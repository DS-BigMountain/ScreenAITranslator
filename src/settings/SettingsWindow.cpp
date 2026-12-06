#include "SettingsWindow.h"
#include "common/AppIdentity.h"
#include "common/I18n.h"
#include "common/OcrLanguage.h"
#include "common/Secret.h"
#include "common/Platform.h"
#include "WinUIRuntime.h"
#include "Store.h"
#include "providers/Catalog.h"
#include "providers/ContentTranslation.h"
#include "providers/RequestParameters.h"
#undef GetCurrentTime
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.h>
#include <winrt/Microsoft.UI.h>
#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Content.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Markup.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Interop.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <shellapi.h>
#include <propsys.h>
#include <propkey.h>
#include <propvarutil.h>
#include <dwrite.h>

namespace sat {
namespace xaml = winrt::Microsoft::UI::Xaml;
using namespace xaml::Controls;
namespace {
struct ColorSwatchPreset {
    const wchar_t* name;
    const wchar_t* englishName;
    COLORREF color;
};
constexpr ColorSwatchPreset kTextColorPresets[]{
    {L"纯白", L"White", RGB(255, 255, 255)},
    {L"纯黑", L"Black", RGB(26, 26, 26)},
    {L"暖黄", L"Warm Yellow", RGB(255, 213, 79)},
    {L"晴空蓝", L"Sky Blue", RGB(96, 205, 255)},
    {L"珊瑚红", L"Coral Red", RGB(255, 107, 107)},
    {L"翠绿", L"Emerald", RGB(105, 219, 124)},
};
int OutlinePresetFromSettings(const Settings& s) {
    if (s.outlineWidth <= 0.05f)
        return 0;
    if (s.outlineStyle == 2)
        return 3;
    if (s.outlineWidth >= 0.75f)
        return 2;
    return 1;
}
std::wstring HotkeyLabel(Hotkey key) {
    if (!key.key)
        return {};
    std::wstring label;
    if (key.modifiers & MOD_CONTROL)
        label += L"Ctrl + ";
    if (key.modifiers & MOD_ALT)
        label += L"Alt + ";
    if (key.modifiers & MOD_SHIFT)
        label += L"Shift + ";
    if (key.modifiers & MOD_WIN)
        label += L"Win + ";
    wchar_t name[64]{};
    auto scan = MapVirtualKeyW(key.key, MAPVK_VK_TO_VSC);
    if (key.key >= VK_PRIOR && key.key <= VK_DELETE)
        scan |= 0x100;
    GetKeyNameTextW(static_cast<LONG>(scan << 16), name, 64);
    return label + (name[0] ? std::wstring(name) : std::to_wstring(key.key));
}
std::wstring FontLabel(IDWriteFontCollection* fonts, const std::wstring& name) {
    if (!fonts || IsEnglishUi())
        return name;
    UINT32 index{};
    BOOL exists{};
    ComPtr<IDWriteFontFamily> family;
    ComPtr<IDWriteLocalizedStrings> names;
    if (FAILED(fonts->FindFamilyName(name.c_str(), &index, &exists)) || !exists ||
        FAILED(fonts->GetFontFamily(index, &family)) || FAILED(family->GetFamilyNames(&names)))
        return name;
    for (auto locale : {L"zh-cn", L"zh-hans", L"zh-sg", L"zh-tw", L"zh-hk", L"zh"}) {
        if (FAILED(names->FindLocaleName(locale, &index, &exists)) || !exists)
            continue;
        UINT32 length{};
        if (FAILED(names->GetStringLength(index, &length)))
            continue;
        std::wstring label(length + 1, L'\0');
        if (SUCCEEDED(names->GetString(index, label.data(), length + 1))) {
            label.resize(length);
            return label;
        }
    }
    return name;
}
const PROPERTYKEY TaskbarProperties[]{PKEY_AppUserModel_ID, PKEY_AppUserModel_RelaunchIconResource,
                                      PKEY_AppUserModel_RelaunchCommand,
                                      PKEY_AppUserModel_RelaunchDisplayNameResource};
void ShowForUser(HWND window, int command) {
    ShowWindow(window, command);
    // A background launch's STARTF_USESHOWWINDOW/SW_HIDE can override the first ShowWindow.
    // An explicit settings request must still reveal the window on that same request.
    SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_SHOWWINDOW);
    SetForegroundWindow(window);
}
} // namespace
struct SettingsWindow::Impl {
    xaml::Hosting::DesktopWindowXamlSource island{nullptr};
    xaml::FrameworkElement root{nullptr};
    xaml::Input::FocusManager::GotFocus_revoker focusGained;
    xaml::Input::FocusManager::LostFocus_revoker focusLost;
    xaml::FrameworkElement::ActualThemeChanged_revoker themeChanged;
    Hotkey hotkeys[4]{};
    bool updating{};
    bool focusPending{};
    bool hotkeyFocusPending{};
    bool customCaption{};
    std::map<std::string, ConnectionProfile> profiles;
    std::string activeProvider;
    std::vector<std::pair<std::wstring, std::wstring>> fontNames;
    COLORREF selectedTextColor{RGB(255, 255, 255)};
    std::vector<std::pair<COLORREF, Button>> colorButtons;
    std::vector<TextBlock> colorLabels;
    std::function<void()> refreshPreview;
    std::function<void()> rebuildLanguagePickers;
    std::function<void()> refreshFontItems;
    template <class T> T Get(const wchar_t* name) const {
        return root.FindName(name).as<T>();
    }
    std::wstring Text(const wchar_t* name) const {
        return std::wstring(Get<TextBox>(name).Text());
    }
    bool On(const wchar_t* name) const {
        return Get<ToggleSwitch>(name).IsOn();
    }
    bool IsHotkeyEditor(xaml::DependencyObject element) const {
        for (; element; element = xaml::Media::VisualTreeHelper::GetParent(element)) {
            if (auto control = element.try_as<TextBox>()) {
                auto name = control.Name();
                if (name == L"Hotkey0" || name == L"Hotkey1" || name == L"Hotkey2" || name == L"Hotkey3")
                    return true;
            }
        }
        return false;
    }
    bool FocusedHotkey() const {
        return Get<SplitView>(L"MainSplit").IsPaneOpen() &&
               Get<StackPanel>(L"SettingsGeneral").Visibility() == xaml::Visibility::Visible &&
               root.XamlRoot() &&
               IsHotkeyEditor(xaml::Input::FocusManager::GetFocusedElement(root.XamlRoot())
                                  .try_as<xaml::DependencyObject>());
    }
    xaml::Media::Brush ThemeBrush(const wchar_t* key) const {
        if (auto found = root.Resources().TryLookup(winrt::box_value(key))) {
            if (auto b = found.try_as<xaml::Media::Brush>())
                return b;
        }
        return xaml::Media::SolidColorBrush(winrt::Microsoft::UI::Colors::Transparent());
    }
    void UpdateLanguageButtons(const Settings& s) const {
        std::wstring srcLabel = Tr(L"自动识别", L"Auto-Detect");
        if (!s.sourceLanguage.empty() && s.sourceLanguage != "auto") {
            try {
                srcLabel = TargetLanguageLabel(FindTextTarget(s.sourceLanguage));
            } catch (const AppError&) {
            }
        }
        Get<TextBlock>(L"SourceLangLabel").Text(srcLabel);
        try {
            Get<TextBlock>(L"TargetLangLabel").Text(TargetLanguageLabel(FindTextTarget(s.screenTargetLanguage)));
        } catch (const AppError&) {
            Get<TextBlock>(L"TargetLangLabel").Text(Tr(L"简体中文", L"Simplified Chinese"));
        }
    }
    std::wstring ReadFont() const {
        const auto name = std::wstring(Get<ComboBox>(L"Font").Text());
        for (const auto& [label, family] : fontNames)
            if (name == label)
                return family;
        return name;
    }
    ConnectionProfile ReadConnection() const {
        ConnectionProfile profile;
        profile.baseUrl = Text(L"BaseUrl");
        {
            auto control = Get<ComboBox>(L"Model");
            auto name = control.Text();
            if (name.empty() && control.SelectedItem())
                name = winrt::unbox_value<winrt::hstring>(control.SelectedItem());
            profile.model = Utf8(std::wstring(name));
            profile.serviceRegion = Utf8(Text(L"ServiceRegion"));
        }
        Secret secret{Utf8(std::wstring(Get<PasswordBox>(L"Key").Password()))};
        profile.encryptedKey = ProtectSecret(secret.value);
        profile.requestParameters = Utf8(Text(L"RequestParameters"));
        if (auto found = profiles.find(activeProvider); found != profiles.end())
            profile.models = found->second.models;
        return profile;
    }
    static void PopulateModels(ComboBox model, const std::vector<std::string>& models,
                               const std::string& current) {
        model.SelectedItem(nullptr);
        model.SelectedIndex(-1);
        model.Items().Clear();
        int selected = -1;
        for (const auto& entry : models) {
            if (entry.empty())
                continue;
            if (entry == current)
                selected = static_cast<int>(model.Items().Size());
            model.Items().Append(winrt::box_value(Wide(entry)));
        }
        if (selected < 0 && !current.empty()) {
            selected = static_cast<int>(model.Items().Size());
            model.Items().Append(winrt::box_value(Wide(current)));
        }
        if (selected >= 0) {
            model.SelectedIndex(selected);
            model.Text(Wide(current));
        } else if (model.Items().Size() == 1) {
            model.SelectedIndex(0);
        } else {
            model.Text(Wide(current));
        }
    }
    double Number(const wchar_t* name) const {
        auto control = Get<NumberBox>(name);
        auto value = control.Value();
        if (!std::isfinite(value))
            throw AppError("settings", "请填写有效数值。");
        return value;
    }
    // A float setting carries binary rounding, so the stored 0.88 reaches the box as 0.8799999952. The
    // box shows stored values through this helper, which trims them to two decimals first.
    static double Displayed(double value) {
        return std::round(value * 100) / 100;
    }
    int Integer(const wchar_t* name) const {
        auto value = Number(name);
        if (std::floor(value) != value)
            throw AppError("settings", "秒数与上下文数量须为整数。");
        return static_cast<int>(value);
    }
};
SettingsWindow::SettingsWindow() = default;
SettingsWindow::~SettingsWindow() {
    Close();
}
xaml::FrameworkElement SettingsWindow::Content() const {
    return ui_ ? ui_->root : nullptr;
}
void SettingsWindow::Show(const Settings& s, const std::string& key, const PersistentState& state,
                          SettingsCallbacks cb, bool visible) {
    WinUIRuntime::EnsureInitialized();
    if (hwnd_) {
        if (visible) {
            ShowForUser(hwnd_, SW_RESTORE);
        }
        return;
    }
    settings_ = s;
    SetUiLanguage(settings_.uiLanguage);
    callbacks_ = std::move(cb);
    page_ = std::clamp(state.tab, 0, 2);
    settingsTab_ = std::clamp(state.settingsTab, 0, 3);
    apiBusy_ = false;
    WNDCLASSEXW wc{sizeof(wc)};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SAT.Settings";
    wc.lpfnWndProc = Proc;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(101));
    wc.hIconSm = static_cast<HICON>(LoadImageW(wc.hInstance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON),
                                               LR_SHARED));
    RegisterClassExW(&wc);
    POINT pt{};
    GetCursorPos(&pt);
    auto mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    auto dpi = GetDpiForSystem();
    int width = std::min(MulDiv(1200, dpi, 96), Width(mi.rcWork)),
        height = std::min(MulDiv(1000, dpi, 96), Height(mi.rcWork));
    int x = mi.rcWork.left + (Width(mi.rcWork) - width) / 2,
        y = mi.rcWork.top + (Height(mi.rcWork) - height) / 2;
    if (state.window) {
        auto r = *state.window;
        auto savedMon = MonitorFromRect(&r, MONITOR_DEFAULTTONULL);
        if (savedMon) {
            mi.cbSize = sizeof(mi);
            GetMonitorInfoW(savedMon, &mi);
            width = std::min(std::max(width, Width(r)), Width(mi.rcWork));
            height = std::min(std::max(height, Height(r)), Height(mi.rcWork));
            x = std::clamp(r.left, mi.rcWork.left, mi.rcWork.right - width);
            y = std::clamp(r.top, mi.rcWork.top, mi.rcWork.bottom - height);
        }
    }
    hwnd_ =
        CreateWindowExW(WS_EX_CONTROLPARENT, wc.lpszClassName, Tr(AppName, L"Screen AI Translator"),
                        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, width, height, nullptr, nullptr,
                        wc.hInstance, this);
    if (!hwnd_)
        throw AppError("settings", "无法创建设置窗口");
    try {
        Build(key);
        UpdateIcons();
        Layout();
        if (visible) {
            ShowForUser(hwnd_, SW_SHOW);
        }
    } catch (...) {
        Close();
        throw;
    }
}
void SettingsWindow::UpdateIcons() {
    auto dpi = GetDpiForWindow(hwnd_);
    auto instance = GetModuleHandleW(nullptr);
    auto large = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                               GetSystemMetricsForDpi(SM_CXICON, dpi),
                                               GetSystemMetricsForDpi(SM_CYICON, dpi), LR_SHARED));
    auto smallIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(101), IMAGE_ICON,
                                                   GetSystemMetricsForDpi(SM_CXSMICON, dpi),
                                                   GetSystemMetricsForDpi(SM_CYSMICON, dpi), LR_SHARED));
    if (!large || !smallIcon)
        throw AppError("settings", TrU8("应用图标资源缺失。", "Application icon resource is missing."));
    std::wstring executable(32768, 0);
    auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size())
        throw AppError("settings", TrU8("无法定位程序路径。", "Unable to locate the executable path."));
    executable.resize(length);
    auto iconPath = std::filesystem::path(executable).parent_path() / Wide(SAT_APP_ICON_NAME);
    if (!std::filesystem::is_regular_file(iconPath))
        throw AppError("settings",
                       TrU8("任务栏图标文件缺失，请完整解压或重新安装程序。",
                            "Taskbar icon file is missing. Please extract the full archive or reinstall the application."));
    ComPtr<IPropertyStore> properties;
    CheckHR(SHGetPropertyStoreForWindow(hwnd_, IID_PPV_ARGS(&properties)), "settings");
    auto property = [&](const PROPERTYKEY& key, const std::wstring& text) {
        PROPVARIANT value{};
        CheckHR(InitPropVariantFromString(text.c_str(), &value), "settings");
        auto result = properties->SetValue(key, value);
        PropVariantClear(&value);
        CheckHR(result, "settings");
    };
    property(PKEY_AppUserModel_RelaunchIconResource, iconPath.wstring() + L",0");
    property(PKEY_AppUserModel_RelaunchCommand, L"\"" + executable + L"\"");
    property(PKEY_AppUserModel_RelaunchDisplayNameResource, L"@" + executable + L",-301");
    property(PKEY_AppUserModel_ID, L"ScreenAITranslator.Desktop");
    auto appWindow = winrt::Microsoft::UI::Windowing::AppWindow::GetFromWindowId(
        winrt::Microsoft::UI::GetWindowIdFromWindow(hwnd_));
    appWindow.SetTaskbarIcon(iconPath.wstring());
    appWindow.SetTitleBarIcon(winrt::Microsoft::UI::GetIconIdFromIcon(smallIcon));
    if (ui_ && ui_->customCaption) {
        auto source = xaml::Media::Imaging::BitmapImage(
            winrt::Windows::Foundation::Uri(L"file:///" + iconPath.generic_wstring()));
        ui_->Get<xaml::Controls::Image>(L"CaptionIcon").Source(source);
        UpdateCaptionTheme();
    }
    // Set both per-window icon slots after XAML hosting has been initialized.
    SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(large));
    SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(smallIcon));
}
void SettingsWindow::UpdateCaptionTheme() {
    if (!ui_ || !ui_->customCaption)
        return;
    using UiColor = winrt::Windows::UI::Color;
    auto reference = [](UiColor color) {
        return winrt::box_value(color).as<winrt::Windows::Foundation::IReference<UiColor>>();
    };
    bool dark = ui_->root.ActualTheme() == xaml::ElementTheme::Dark;
    auto title = winrt::Microsoft::UI::Windowing::AppWindow::GetFromWindowId(
                     winrt::Microsoft::UI::GetWindowIdFromWindow(hwnd_))
                     .TitleBar();
    title.ButtonBackgroundColor(reference({0, 0, 0, 0}));
    title.ButtonInactiveBackgroundColor(reference({0, 0, 0, 0}));
    title.ButtonForegroundColor(reference(dark ? UiColor{255, 242, 242, 242} : UiColor{255, 27, 27, 27}));
    title.ButtonInactiveForegroundColor(
        reference(dark ? UiColor{255, 150, 150, 150} : UiColor{255, 110, 110, 110}));
    title.ButtonHoverBackgroundColor(
        reference(dark ? UiColor{255, 54, 54, 54} : UiColor{255, 234, 234, 234}));
}
void SettingsWindow::Close() {
    SetUiLanguage(settings_.uiLanguage);
    textPage_.Detach();
    SetHotkeyEditing(false);
    if (ui_) {
        ui_->focusGained.revoke();
        ui_->focusLost.revoke();
        ui_->themeChanged.revoke();
        ui_->updating = true;
        if (ui_->root)
            ui_->Get<PasswordBox>(L"Key").Password(L"");
        if (ui_->island) {
            ui_->island.Content(nullptr);
            ui_->island.Close();
        }
        ui_.reset();
    }
    if (hwnd_) {
        ComPtr<IPropertyStore> properties;
        if (SUCCEEDED(SHGetPropertyStoreForWindow(hwnd_, IID_PPV_ARGS(&properties)))) {
            PROPVARIANT empty{};
            for (const auto& key : TaskbarProperties)
                properties->SetValue(key, empty);
        }
        DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
}
void SettingsWindow::Layout() {
    if (!ui_ || !ui_->island)
        return;
    RECT r{};
    GetClientRect(hwnd_, &r);
    auto dpi = GetDpiForWindow(hwnd_);
    const double logicalW = MulDiv(Width(r), 96, dpi);
    const double logicalH = MulDiv(Height(r), 96, dpi);
    const bool compact = logicalH < 720 || logicalW < 960;
    ui_->Get<Grid>(L"TextPage")
        .Padding(compact ? xaml::Thickness{16, 10, 16, 14} : xaml::Thickness{24, 14, 24, 18});
    ui_->Get<Grid>(L"TextPage").RowSpacing(compact ? 10 : 12);
    ui_->Get<Border>(L"LanguageCard")
        .Padding(compact ? xaml::Thickness{12, 8, 12, 8} : xaml::Thickness{16, 10, 16, 10});
    ui_->Get<SplitView>(L"MainSplit").OpenPaneLength(std::clamp(logicalW * 0.44, 380.0, 500.0));
    textPage_.AdaptLayout(compact);
    if (ui_->customCaption) {
        auto title = winrt::Microsoft::UI::Windowing::AppWindow::GetFromWindowId(
                         winrt::Microsoft::UI::GetWindowIdFromWindow(hwnd_))
                         .TitleBar();
        std::array<winrt::Windows::Graphics::RectInt32, 1> drag{
            {{0, 0, std::max(1, Width(r) - title.RightInset()), MulDiv(46, dpi, 96)}}};
        title.SetDragRectangles(drag);
    }
    ui_->island.SiteBridge().MoveAndResize({0, 0, Width(r), Height(r)});
    ui_->island.SiteBridge().Show();
}
void SettingsWindow::Build(const std::string& key) {
    ui_ = std::make_unique<Impl>();
    ui_->updating = true;
    ui_->profiles = settings_.connectionProfiles;
    ui_->activeProvider = settings_.provider;
    auto resource = FindResourceW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(201), RT_RCDATA);
    if (!resource)
        throw AppError("settings", "界面资源缺失");
    auto loaded = LoadResource(GetModuleHandleW(nullptr), resource);
    auto bytes = static_cast<const char*>(LockResource(loaded));
    auto size = SizeofResource(GetModuleHandleW(nullptr), resource);
    ui_->root = xaml::Markup::XamlReader::Load(Wide(std::string(bytes, size))).as<xaml::FrameworkElement>();
    if (winrt::Microsoft::UI::Windowing::AppWindowTitleBar::IsCustomizationSupported()) {
        auto title = winrt::Microsoft::UI::Windowing::AppWindow::GetFromWindowId(
                         winrt::Microsoft::UI::GetWindowIdFromWindow(hwnd_))
                         .TitleBar();
        title.ExtendsContentIntoTitleBar(true);
        title.PreferredHeightOption(winrt::Microsoft::UI::Windowing::TitleBarHeightOption::Tall);
        title.IconShowOptions(winrt::Microsoft::UI::Windowing::IconShowOptions::HideIconAndSystemMenu);
        ui_->customCaption = true;
        ui_->Get<Grid>(L"CaptionBar").Visibility(xaml::Visibility::Visible);
        ui_->themeChanged = ui_->root.ActualThemeChanged(
            winrt::auto_revoke, [this](auto const&, auto const&) { UpdateCaptionTheme(); });
    }
    ui_->island = xaml::Hosting::DesktopWindowXamlSource();
    ui_->island.Initialize(winrt::Microsoft::UI::GetWindowIdFromWindow(hwnd_));
    ui_->island.Content(ui_->root);
    ui_->island.TakeFocusRequested([this](auto const&, auto const& args) {
        auto reason = args.Request().Reason();
        if (!ui_->focusPending && (reason == xaml::Hosting::XamlSourceFocusNavigationReason::First ||
                                   reason == xaml::Hosting::XamlSourceFocusNavigationReason::Last)) {
            ui_->focusPending = true;
            PostMessageW(hwnd_, WM_APP + 43, static_cast<WPARAM>(reason), 0);
        }
    });
    auto text = [&](const wchar_t* name, const std::wstring& value) { ui_->Get<TextBox>(name).Text(value); };
    auto toggle = [&](const wchar_t* name, bool value) { ui_->Get<ToggleSwitch>(name).IsOn(value); };
    auto number = [&](const wchar_t* name, double value) {
        ui_->Get<NumberBox>(name).Value(SettingsWindow::Impl::Displayed(value));
    };
    toggle(L"Startup", settings_.startup);
    toggle(L"Tray", settings_.tray);
    ui_->Get<ComboBox>(L"UiLanguage").SelectedIndex(settings_.uiLanguage == "en" ? 1 : 0);
    for (const auto& preset : ProviderPresets())
        ui_->Get<ComboBox>(L"Provider").Items().Append(winrt::box_value(PresetDisplayName(preset)));
    for (size_t i = 0; i < ProviderPresets().size(); ++i) {
        if (settings_.provider == ProviderPresets()[i].id)
            ui_->Get<ComboBox>(L"Provider").SelectedIndex(int(i));
    }
    text(L"BaseUrl", settings_.baseUrl);
    ui_->Get<PasswordBox>(L"Key").Password(Wide(key));
    text(L"ServiceRegion", Wide(settings_.serviceRegion));
    toggle(L"TraceEnabled", settings_.traceEnabled);
    ui_->Get<ComboBox>(L"ProxyMode").SelectedIndex(settings_.proxyMode);
    text(L"ProxyAddress", settings_.proxyAddress);
    {
        const auto found = ui_->profiles.find(settings_.provider);
        const auto savedModels =
            found != ui_->profiles.end() ? found->second.models : std::vector<std::string>{};
        SettingsWindow::Impl::PopulateModels(ui_->Get<ComboBox>(L"Model"), savedModels, settings_.model);
    }
    number(L"Timeout", settings_.timeoutSeconds);
    text(L"RequestParameters", Wide(settings_.requestParameters));
    ui_->Get<ComboBox>(L"OcrMode").SelectedIndex(OcrSelectionFromMode(settings_.ocrMode));
    ui_->UpdateLanguageButtons(settings_);
    auto fonts = ui_->Get<ComboBox>(L"Font");
    ComPtr<IDWriteFactory> fontFactory;
    ComPtr<IDWriteFontCollection> fontCollection;
    if (SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                      reinterpret_cast<IUnknown**>(fontFactory.GetAddressOf()))))
        fontFactory->GetSystemFontCollection(&fontCollection);
    auto populateFonts = [this, fontCollection] {
        auto fonts = ui_->Get<ComboBox>(L"Font");
        const auto currentFamily = ui_->fontNames.empty() ? settings_.font : ui_->ReadFont();
        fonts.Items().Clear();
        ui_->fontNames.clear();
        int selectedFont = -1;
        for (auto name : {L"Microsoft YaHei UI", L"Microsoft YaHei", L"SimSun", L"SimHei", L"KaiTi", L"FangSong",
                          L"Segoe UI", L"Arial", L"Times New Roman", L"Consolas", L"Yu Gothic UI", L"Meiryo"}) {
            auto label = FontLabel(fontCollection.Get(), name);
            if (currentFamily == name || currentFamily == label)
                selectedFont = int(fonts.Items().Size());
            fonts.Items().Append(winrt::box_value(label));
            ui_->fontNames.emplace_back(label, name);
        }
        if (selectedFont < 0) {
            selectedFont = int(fonts.Items().Size());
            auto label = FontLabel(fontCollection.Get(), currentFamily);
            fonts.Items().Append(winrt::box_value(label));
            ui_->fontNames.emplace_back(label, currentFamily);
        }
        fonts.SelectedIndex(selectedFont);
        fonts.Text(ui_->fontNames[selectedFont].first);
    };
    ui_->refreshFontItems = populateFonts;
    populateFonts();
    fonts.SelectionChanged([this](auto const& sender, auto const&) {
        auto control = sender.template as<ComboBox>();
        auto index = control.SelectedIndex();
        if (index >= 0 && index < int(ui_->fontNames.size()))
            control.Text(ui_->fontNames.at(index).first);
    });
    toggle(L"MatchTextColor", settings_.matchTextColor);
    toggle(L"AutoFont", settings_.autoFont);
    ui_->Get<Slider>(L"FontSizeSlider").Value(std::clamp(double(settings_.fontSize), 12.0, 48.0));
    ui_->selectedTextColor = settings_.textColor;
    ui_->Get<ComboBox>(L"OutlinePreset").SelectedIndex(OutlinePresetFromSettings(settings_));
    const double initialOpacityPct =
        std::round(std::clamp(double(settings_.backgroundOpacity), 0.1, 1.0) * 20.0) * 5.0;
    ui_->Get<Slider>(L"OpacitySlider").Value(initialOpacityPct);
    auto swatches = ui_->Get<Grid>(L"ColorSwatches");
    auto refreshSwatches = [this] {
        auto normalBg = xaml::Media::SolidColorBrush(winrt::Microsoft::UI::Colors::Transparent());
        auto selectedBg = ui_->ThemeBrush(L"UiUser");
        auto selectedBorder = ui_->ThemeBrush(L"UiAccent");
        auto normalBorder = ui_->ThemeBrush(L"UiBorder");
        for (const auto& [col, btn] : ui_->colorButtons) {
            const bool active = col == ui_->selectedTextColor;
            btn.Background(active ? selectedBg : normalBg);
            btn.BorderBrush(active ? selectedBorder : normalBorder);
        }
    };
    for (size_t k = 0; k < std::size(kTextColorPresets); ++k) {
        const auto& preset = kTextColorPresets[k];
        Button btn;
        btn.HorizontalAlignment(xaml::HorizontalAlignment::Stretch);
        btn.HorizontalContentAlignment(xaml::HorizontalAlignment::Left);
        btn.Padding({10, 6, 10, 6});
        btn.CornerRadius({6, 6, 6, 6});
        btn.BorderThickness({1, 1, 1, 1});
        StackPanel inner;
        inner.Orientation(Orientation::Horizontal);
        inner.Spacing(6);
        Border dot;
        dot.Width(12);
        dot.Height(12);
        dot.CornerRadius({6, 6, 6, 6});
        dot.BorderThickness({1, 1, 1, 1});
        dot.BorderBrush(ui_->ThemeBrush(L"UiBorder"));
        dot.Background(xaml::Media::SolidColorBrush(winrt::Windows::UI::Color{
            255, GetRValue(preset.color), GetGValue(preset.color), GetBValue(preset.color)}));
        TextBlock lbl;
        lbl.Text(IsEnglishUi() ? preset.englishName : preset.name);
        lbl.FontSize(13);
        inner.Children().Append(dot);
        inner.Children().Append(lbl);
        ui_->colorLabels.push_back(lbl);
        btn.Content(inner);
        COLORREF col = preset.color;
        btn.Click([this, col, refreshSwatches](auto const&, auto const&) {
            ui_->selectedTextColor = col;
            refreshSwatches();
            const bool autoCol = ui_->On(L"MatchTextColor");
            if (!autoCol) {
                ui_->Get<TextBlock>(L"FontPreview")
                    .Foreground(xaml::Media::SolidColorBrush(
                        winrt::Windows::UI::Color{255, GetRValue(col), GetGValue(col), GetBValue(col)}));
            }
        });
        Grid::SetRow(btn, int(k / 3));
        Grid::SetColumn(btn, int(k % 3));
        swatches.Children().Append(btn);
        ui_->colorButtons.emplace_back(col, btn);
    }
    refreshSwatches();
    for (int i = 0; i < 4; ++i) {
        ui_->hotkeys[i] = settings_.hotkeys[i];
        auto name = L"Hotkey" + std::to_wstring(i);
        auto control = ui_->Get<TextBox>(name.c_str());
        control.Text(HotkeyLabel(ui_->hotkeys[i]));
        control.PreviewKeyDown([this, i](auto const& sender, xaml::Input::KeyRoutedEventArgs const& e) {
            auto key = static_cast<UINT>(e.Key());
            if (key == VK_TAB)
                return;
            e.Handled(true);
            if (key == VK_CONTROL || key == VK_MENU || key == VK_SHIFT || key == VK_LWIN || key == VK_RWIN)
                return;
            Hotkey next{};
            if (key != VK_BACK && key != VK_DELETE) {
                next.key = key;
                if (GetKeyState(VK_CONTROL) < 0)
                    next.modifiers |= MOD_CONTROL;
                if (GetKeyState(VK_MENU) < 0)
                    next.modifiers |= MOD_ALT;
                if (GetKeyState(VK_SHIFT) < 0)
                    next.modifiers |= MOD_SHIFT;
                if (GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0)
                    next.modifiers |= MOD_WIN;
            }
            ui_->hotkeys[i] = next;
            sender.template as<TextBox>().Text(HotkeyLabel(next));
        });
    }
    auto focusChanged = [this](auto const&, auto const&) {
        if (ui_ && !ui_->hotkeyFocusPending) {
            // FocusManager notifications precede the committed focus state.
            ui_->hotkeyFocusPending = true;
            PostMessageW(hwnd_, WM_APP + 44, 0, 0);
        }
    };
    ui_->focusGained = xaml::Input::FocusManager::GotFocus(winrt::auto_revoke, focusChanged);
    ui_->focusLost = xaml::Input::FocusManager::LostFocus(winrt::auto_revoke, focusChanged);
    auto leaveEditor = xaml::Input::PointerEventHandler(
        [this](auto const&, xaml::Input::PointerRoutedEventArgs const& args) {
            if (hotkeyEditing_ &&
                !ui_->IsHotkeyEditor(args.OriginalSource().try_as<xaml::DependencyObject>())) {
                ui_->Get<Button>(L"Close").Focus(xaml::FocusState::Programmatic);
                SetHotkeyEditing(false);
            }
        });
    ui_->root.AddHandler(xaml::UIElement::PointerPressedEvent(), winrt::box_value(leaveEditor), true);
    ui_->Get<Button>(L"SettingsTab0").Click([this](auto const&, auto const&) { SelectSettingsTab(0); });
    ui_->Get<Button>(L"SettingsTab1").Click([this](auto const&, auto const&) { SelectSettingsTab(1); });
    SelectSettingsTab(settingsTab_);
    ui_->Get<HyperlinkButton>(L"TextConnection").Click([this](auto const&, auto const&) {
        SelectSettingsTab(1);
        ui_->Get<SplitView>(L"MainSplit").IsPaneOpen(true);
    });
    ui_->Get<Button>(L"OpenSettingsDrawer").Click([this](auto const&, auto const&) {
        SelectSettingsTab(settingsTab_);
        ui_->Get<SplitView>(L"MainSplit").IsPaneOpen(true);
    });
    ui_->Get<Button>(L"CloseDrawer").Click([this](auto const&, auto const&) {
        ui_->Get<SplitView>(L"MainSplit").IsPaneOpen(false);
        SetHotkeyEditing(false);
    });
    ui_->Get<ToggleSwitch>(L"TraceEnabled").Toggled([this](auto const&, auto const&) {
        if (ui_->updating)
            return;
        const bool enabled = ui_->On(L"TraceEnabled");
        settings_.traceEnabled = enabled;
        try {
            if (callbacks_.traceChanged)
                callbacks_.traceChanged(enabled);
        } catch (...) {
            Status(Tr(L"日志开关未保存，当前选择在本次会话中有效。",
                      L"Logging preference was not saved; active for this session only."));
        }
    });
    ui_->Get<Button>(L"ExportLogs").Click([this](auto const&, auto const&) {
        try {
            if (callbacks_.exportLogs) {
                const auto msg = callbacks_.exportLogs(hwnd_);
                if (!msg.empty())
                    Status(msg);
            }
        } catch (const AppError& e) {
            Status(Wide(e.what()));
        } catch (...) {
            Status(Tr(L"导出日志失败，请检查保存路径权限。",
                      L"Failed to export logs. Check write permissions for the target folder."));
        }
    });
    auto attachLanguagePicker = [this](const wchar_t* buttonName, bool includeAuto) {
        auto anchor = ui_->Get<Button>(buttonName);
        Flyout flyout;
        flyout.Placement(xaml::Controls::Primitives::FlyoutPlacementMode::BottomEdgeAlignedLeft);
        if (auto styleObj = ui_->root.Resources().TryLookup(winrt::box_value(L"LangFlyoutPresenterStyle"))) {
            if (auto presenterStyle = styleObj.try_as<xaml::Style>())
                flyout.FlyoutPresenterStyle(presenterStyle);
        }
        xaml::Style itemStyle{nullptr};
        if (auto itemStyleObj = ui_->root.Resources().TryLookup(winrt::box_value(L"LangItemButtonStyle")))
            itemStyle = itemStyleObj.try_as<xaml::Style>();

        Grid rootGrid;
        rootGrid.Width(520);
        rootGrid.Height(420);
        rootGrid.ColumnSpacing(6);
        ColumnDefinition leftCol, rightCol;
        leftCol.Width(xaml::GridLength{1, xaml::GridUnitType::Star});
        rightCol.Width(xaml::GridLength{0, xaml::GridUnitType::Auto});
        rootGrid.ColumnDefinitions().Append(leftCol);
        rootGrid.ColumnDefinitions().Append(rightCol);

        ScrollViewer scroll;
        scroll.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        scroll.HorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        scroll.HorizontalScrollMode(ScrollMode::Disabled);
        Grid::SetColumn(scroll, 0);

        StackPanel listStack;
        listStack.HorizontalAlignment(xaml::HorizontalAlignment::Stretch);
        listStack.Spacing(6);
        listStack.Padding({2, 2, 14, 6});

        TextBlock title;
        title.Text(includeAuto ? Tr(L"全部语言（识别语种）", L"All Languages (Source)")
                               : Tr(L"全部语言（目标语言）", L"All Languages (Target)"));
        title.FontSize(12);
        title.Foreground(ui_->ThemeBrush(L"UiSecondary"));
        title.Margin({4, 0, 0, 2});
        listStack.Children().Append(title);

        auto makeItemContent = [](const std::wstring& labelText) {
            TextBlock tb;
            tb.Text(labelText);
            tb.FontSize(14);
            tb.TextTrimming(xaml::TextTrimming::CharacterEllipsis);
            return tb;
        };

        Button autoBtn{nullptr};
        if (includeAuto) {
            autoBtn = Button();
            if (itemStyle)
                autoBtn.Style(itemStyle);
            autoBtn.Content(makeItemContent(Tr(L"自动识别", L"Auto-Detect")));
            autoBtn.HorizontalAlignment(xaml::HorizontalAlignment::Left);
            autoBtn.MinWidth(148);
            autoBtn.Click([this, flyout](auto const&, auto const&) {
                flyout.Hide();
                settings_.sourceLanguage = "auto";
                ui_->UpdateLanguageButtons(settings_);
                textPage_.SetSourceLanguage("auto");
                try {
                    if (callbacks_.workbenchLanguages)
                        callbacks_.workbenchLanguages(settings_.sourceLanguage,
                                                      settings_.screenTargetLanguage);
                } catch (...) {
                    Status(Tr(L"语言设置未保存，当前选择在本次会话中有效。",
                              L"Language setting was not saved; active for this session only."));
                }
            });
            listStack.Children().Append(autoBtn);
        }

        std::vector<std::pair<char, xaml::UIElement>> headers;
        auto entries = std::make_shared<std::vector<std::pair<std::string, Button>>>();
        for (char ch = 'A'; ch <= 'Z'; ++ch) {
            std::vector<const TargetLanguage*> groupItems;
            for (const auto& lang : TextTargetLanguages()) {
                const char groupKey = IsEnglishUi()
                                          ? static_cast<char>(std::toupper(static_cast<unsigned char>(lang.english[0])))
                                          : lang.group;
                if (groupKey == ch)
                    groupItems.push_back(&lang);
            }
            if (groupItems.empty())
                continue;
            if (IsEnglishUi()) {
                std::sort(groupItems.begin(), groupItems.end(), [](const auto* a, const auto* b) {
                    return std::string_view(a->english) < std::string_view(b->english);
                });
            }
            TextBlock hdr;
            hdr.Text(std::wstring(1, wchar_t(ch)));
            hdr.FontSize(12);
            hdr.Foreground(ui_->ThemeBrush(L"UiSecondary"));
            hdr.Margin({4, 6, 0, 0});
            listStack.Children().Append(hdr);
            headers.emplace_back(ch, hdr);
            Grid groupGrid;
            groupGrid.HorizontalAlignment(xaml::HorizontalAlignment::Stretch);
            groupGrid.ColumnSpacing(6);
            groupGrid.RowSpacing(4);
            for (int c = 0; c < 3; ++c) {
                ColumnDefinition col;
                col.Width(xaml::GridLength{1, xaml::GridUnitType::Star});
                groupGrid.ColumnDefinitions().Append(col);
            }
            const int rows = int((groupItems.size() + 2) / 3);
            for (int r = 0; r < rows; ++r) {
                RowDefinition rowDef;
                rowDef.Height(xaml::GridLength{0, xaml::GridUnitType::Auto});
                groupGrid.RowDefinitions().Append(rowDef);
            }
            for (size_t k = 0; k < groupItems.size(); ++k) {
                const auto* lang = groupItems[k];
                Button itemBtn;
                if (itemStyle)
                    itemBtn.Style(itemStyle);
                itemBtn.Content(makeItemContent(TargetLanguageLabel(*lang)));
                std::string langId(lang->id);
                itemBtn.Click([this, flyout, includeAuto, langId](auto const&, auto const&) {
                    flyout.Hide();
                    if (includeAuto) {
                        settings_.sourceLanguage = langId;
                        textPage_.SetSourceLanguage(langId);
                    } else {
                        settings_.screenTargetLanguage = langId;
                        settings_.textTargetLanguage = langId;
                        textPage_.SetTargetLanguage(langId);
                    }
                    ui_->UpdateLanguageButtons(settings_);
                    try {
                        if (callbacks_.workbenchLanguages)
                            callbacks_.workbenchLanguages(settings_.sourceLanguage,
                                                          settings_.screenTargetLanguage);
                    } catch (...) {
                        Status(Tr(L"语言设置未保存，当前选择在本次会话中有效。",
                                  L"Language setting was not saved; active for this session only."));
                    }
                });
                Grid::SetRow(itemBtn, int(k / 3));
                Grid::SetColumn(itemBtn, int(k % 3));
                groupGrid.Children().Append(itemBtn);
                entries->emplace_back(langId, itemBtn);
            }
            listStack.Children().Append(groupGrid);
        }
        scroll.Content(listStack);
        rootGrid.Children().Append(scroll);

        StackPanel indexRail;
        indexRail.VerticalAlignment(xaml::VerticalAlignment::Center);
        indexRail.Spacing(1);
        Grid::SetColumn(indexRail, 1);
        for (const auto& [ch, hdr] : headers) {
            Button jumpBtn;
            jumpBtn.Content(winrt::box_value(std::wstring(1, wchar_t(ch))));
            jumpBtn.Width(22);
            jumpBtn.Height(16);
            jumpBtn.MinHeight(16);
            jumpBtn.MinWidth(22);
            jumpBtn.Padding({0, 0, 0, 0});
            jumpBtn.FontSize(11);
            jumpBtn.Background(
                xaml::Media::SolidColorBrush(winrt::Microsoft::UI::Colors::Transparent()));
            jumpBtn.BorderThickness({0, 0, 0, 0});
            jumpBtn.Foreground(ui_->ThemeBrush(L"UiSecondary"));
            jumpBtn.Click([scroll, listStack, hdr](auto const&, auto const&) {
                auto pt = hdr.TransformToVisual(listStack).TransformPoint({0.f, 0.f});
                scroll.ChangeView(
                    nullptr,
                    winrt::box_value(static_cast<double>(pt.Y))
                        .as<winrt::Windows::Foundation::IReference<double>>(),
                    nullptr, false);
            });
            indexRail.Children().Append(jumpBtn);
        }
        rootGrid.Children().Append(indexRail);

        flyout.Opening([this, includeAuto, autoBtn, entries](auto const&, auto const&) {
            const std::string& active =
                includeAuto ? (settings_.sourceLanguage.empty() ? std::string("auto")
                                                                : settings_.sourceLanguage)
                            : settings_.screenTargetLanguage;
            auto normalBg = xaml::Media::SolidColorBrush(winrt::Microsoft::UI::Colors::Transparent());
            auto selectedBg = ui_->ThemeBrush(L"UiUser");
            auto normalFg = ui_->ThemeBrush(L"UiText");
            auto selectedFg = ui_->ThemeBrush(L"UiAccent");
            auto applyHighlight = [&](Button b, bool selected) {
                b.Background(selected ? selectedBg : normalBg);
                b.Foreground(selected ? selectedFg : normalFg);
                if (auto tb = b.Content().try_as<TextBlock>())
                    tb.Foreground(selected ? selectedFg : normalFg);
            };
            if (autoBtn)
                applyHighlight(autoBtn, active == "auto");
            for (const auto& [id, btn] : *entries)
                applyHighlight(btn, id == active);
        });
        flyout.Content(rootGrid);
        anchor.Flyout(flyout);
    };
    ui_->rebuildLanguagePickers = [attachLanguagePicker] {
        attachLanguagePicker(L"SourceLangPicker", true);
        attachLanguagePicker(L"TargetLangPicker", false);
    };
    ui_->rebuildLanguagePickers();
    ui_->Get<Button>(L"SwapLanguages").Click([this](auto const&, auto const&) {
        const std::string oldSource = settings_.sourceLanguage.empty() ? "auto" : settings_.sourceLanguage;
        const std::string oldTarget = settings_.screenTargetLanguage;
        const std::string nextTarget =
            oldSource != "auto" ? oldSource : (oldTarget == "zh-Hans" ? "en" : "zh-Hans");
        const std::string nextSource = oldTarget;
        settings_.sourceLanguage = nextSource;
        settings_.screenTargetLanguage = nextTarget;
        settings_.textTargetLanguage = nextTarget;
        ui_->UpdateLanguageButtons(settings_);
        textPage_.SetSourceLanguage(nextSource);
        textPage_.SetTargetLanguage(nextTarget);
        try {
            if (callbacks_.workbenchLanguages)
                callbacks_.workbenchLanguages(settings_.sourceLanguage, settings_.screenTargetLanguage);
        } catch (...) {
            Status(Tr(L"语言设置未保存，当前选择在本次会话中有效。",
                      L"Language setting was not saved; active for this session only."));
        }
    });
    auto button = [&](const wchar_t* name, std::function<void()> action) {
        auto control = ui_->Get<Button>(name);
        xaml::Automation::AutomationProperties::SetAutomationId(control, name);
        control.Click([this, action](auto const&, auto const&) {
            try {
                action();
            } catch (const AppError& e) {
                Status(Wide(e.what()));
            } catch (const winrt::hresult_error&) {
                Status(Tr(L"界面操作未完成。", L"UI action could not be completed."));
            } catch (...) {
                Status(Tr(L"操作未完成，请检查设置。", L"Operation failed. Please check settings."));
            }
        });
    };
    button(L"Apply", [this] { Save(); });
    button(L"Close", [this] { PostMessageW(hwnd_, WM_CLOSE, 0, 0); });
    button(L"FetchModels", [this] { StartApi(true); });
    button(L"TestApi", [this] { StartApi(false); });
    button(L"FormatRequestParameters", [this] {
        auto editor = ui_->Get<TextBox>(L"RequestParameters");
        auto formatted = ParseRequestParameters(Utf8(std::wstring(editor.Text()))).dump(2);
        editor.Text(Wide(formatted));
        Status(Tr(L"JSON 格式有效；字段支持范围以所选服务的官方定义为准。",
                  L"Valid JSON. Supported fields follow the selected service's documentation."));
    });
    for (auto [name, action] : std::initializer_list<std::pair<const wchar_t*, SettingsAction>>{
             {L"Translate", SettingsAction::Translate},
             {L"ContinuousTranslate", SettingsAction::ContinuousTranslate},
             {L"TranslateFixed", SettingsAction::FixedTranslate}}) {
        button(name, [this, action] {
            if (callbacks_.action)
                callbacks_.action(action);
        });
    }
    ui_->Get<TextBox>(L"BaseUrl")
        .RegisterPropertyChangedCallback(TextBox::TextProperty(),
                                         [this](auto const&, auto const&) { InvalidateModels(); });
    ui_->Get<PasswordBox>(L"Key").RegisterPropertyChangedCallback(
        PasswordBox::PasswordProperty(), [this](auto const&, auto const&) { InvalidateModels(); });
    ui_->Get<ComboBox>(L"Provider")
        .RegisterPropertyChangedCallback(
            xaml::Controls::Primitives::Selector::SelectedIndexProperty(), [this](auto const&, auto const&) {
                if (ui_->updating)
                    return;
                auto index = ui_->Get<ComboBox>(L"Provider").SelectedIndex();
                if (index < 0)
                    return;
                const auto& preset = ProviderPresets().at(index);
                if (ui_->activeProvider == preset.id)
                    return;
                auto previous = ui_->ReadConnection();
                auto& profiles = ui_->profiles;
                auto found = profiles.find(preset.id);
                ConnectionProfile next = found == profiles.end()
                                             ? ConnectionProfile{preset.url, preset.model, {}, {}}
                                             : found->second;
                Secret secret{UnprotectSecret(next.encryptedKey)};
                profiles[ui_->activeProvider] = std::move(previous);
                ui_->updating = true;
                struct Reset {
                    bool& value;
                    ~Reset() {
                        value = false;
                    }
                } reset{ui_->updating};
                ui_->Get<PasswordBox>(L"Key").Password(Wide(secret.value));
                ui_->Get<TextBox>(L"BaseUrl").Text(next.baseUrl);
                ui_->Get<TextBox>(L"RequestParameters").Text(Wide(next.requestParameters));
                {
                    SettingsWindow::Impl::PopulateModels(ui_->Get<ComboBox>(L"Model"), next.models,
                                                         next.model);
                    ui_->Get<TextBox>(L"ServiceRegion").Text(Wide(next.serviceRegion));
                }
                ui_->activeProvider = preset.id;
                UpdateTranslationMode();
                ui_->Get<TextBlock>(L"ApiResult")
                    .Text(Tr(L"已切换连接草稿。切回可恢复原配置；点击保存设置后写入磁盘。",
                             L"Switched connection draft. Switch back to restore, or Save to persist."));
            });
    auto dependent = [this] {
        const bool autoFont = ui_->On(L"AutoFont");
        const bool matchColor = ui_->On(L"MatchTextColor");
        const int fontSize = std::clamp(int(std::lround(ui_->Get<Slider>(L"FontSizeSlider").Value())), 12, 48);
        const int opacityPct = std::clamp(int(std::lround(ui_->Get<Slider>(L"OpacitySlider").Value())), 10, 100);
        const int outlineIdx = std::clamp(ui_->Get<ComboBox>(L"OutlinePreset").SelectedIndex(), 0, 3);
        ui_->Get<Grid>(L"FontSizeRow")
            .Visibility(autoFont ? xaml::Visibility::Collapsed : xaml::Visibility::Visible);
        ui_->Get<StackPanel>(L"ColorPaletteRow")
            .Visibility(matchColor ? xaml::Visibility::Collapsed : xaml::Visibility::Visible);
        ui_->Get<TextBlock>(L"FontSizeValueText")
            .Text(std::to_wstring(fontSize) + Tr(L" 号", L" pt"));
        ui_->Get<TextBlock>(L"OpacityValueText").Text(std::to_wstring(opacityPct) + L"%");
        ui_->Get<TextBox>(L"ProxyAddress")
            .IsEnabled(!apiBusy_ && ui_->Get<ComboBox>(L"ProxyMode").SelectedIndex() == 2);
        auto preview = ui_->Get<TextBlock>(L"FontPreview");
        preview.FontFamily(xaml::Media::FontFamily(ui_->ReadFont()));
        preview.FontSize(autoFont ? 20.0 : double(fontSize));
        if (matchColor) {
            preview.Foreground(ui_->ThemeBrush(L"UiText"));
        } else {
            preview.Foreground(xaml::Media::SolidColorBrush(winrt::Windows::UI::Color{
                255, GetRValue(ui_->selectedTextColor), GetGValue(ui_->selectedTextColor),
                GetBValue(ui_->selectedTextColor)}));
        }
        ui_->Get<Border>(L"PreviewCover").Opacity(double(opacityPct) / 100.0);
        const wchar_t* outlineLabels[]{Tr(L"无描边", L"None"), Tr(L"清晰细边", L"Fine"),
                                       Tr(L"醒目粗边", L"Bold"), Tr(L"柔和光晕", L"Glow")};
        std::wstring summary = (autoFont ? std::wstring(Tr(L"自动字号", L"Auto size"))
                                         : std::to_wstring(fontSize) + Tr(L" 号", L" pt")) +
                               L" · " + (matchColor ? Tr(L"自动配色", L"Auto color") : Tr(L"指定颜色", L"Fixed color")) +
                               L" · " + outlineLabels[outlineIdx] + Tr(L" · 遮盖 ", L" · Cover ") +
                               std::to_wstring(opacityPct) + L"%";
        ui_->Get<TextBlock>(L"PreviewSummary").Text(summary);
    };
    ui_->refreshPreview = dependent;
    for (auto name : {L"AutoFont", L"MatchTextColor"})
        ui_->Get<ToggleSwitch>(name).Toggled([dependent](auto const&, auto const&) { dependent(); });
    dependent();
    fonts.RegisterPropertyChangedCallback(ComboBox::TextProperty(),
                                          [dependent](auto const&, auto const&) { dependent(); });
    ui_->Get<Slider>(L"FontSizeSlider").ValueChanged([dependent](auto const&, auto const&) { dependent(); });
    ui_->Get<Slider>(L"OpacitySlider").ValueChanged([dependent](auto const&, auto const&) { dependent(); });
    ui_->Get<ComboBox>(L"OutlinePreset").SelectionChanged([dependent](auto const&, auto const&) { dependent(); });
    ui_->Get<ComboBox>(L"ProxyMode").SelectionChanged([dependent](auto const&, auto const&) { dependent(); });
    ui_->Get<ComboBox>(L"UiLanguage").SelectionChanged([this](auto const& sender, auto const&) {
        if (ui_->updating)
            return;
        const int idx = sender.template as<ComboBox>().SelectedIndex();
        SetUiLanguage(idx == 1 ? "en" : "zh-CN");
        ApplyUiLanguage();
    });
    UpdateTranslationMode();
    textPage_.Attach(ui_->root, hwnd_, settings_, key, [this](const std::string& language) {
        try {
            if (callbacks_.targetLanguage)
                callbacks_.targetLanguage(language);
            settings_.textTargetLanguage = language;
        } catch (...) {
            Status(Tr(L"目标语言未保存，当前选择在本次会话中有效。",
                      L"Target language was not saved; active for this session only."));
        }
    });
    ApplyUiLanguage();
    ui_->updating = false;
}
void SettingsWindow::SelectPage(int page) {
    page_ = std::clamp(page, 0, 2);
}
void SettingsWindow::ApplyUiLanguage() {
    if (!ui_ || !ui_->root)
        return;
    const bool previousUpdating = ui_->updating;
    ui_->updating = true;
    struct Restore {
        bool& target;
        bool prev;
        ~Restore() {
            target = prev;
        }
    } restore{ui_->updating, previousUpdating};

    if (hwnd_)
        SetWindowTextW(hwnd_, Tr(AppName, L"Screen AI Translator"));
    ui_->Get<TextBlock>(L"CaptionTitle").Text(Tr(AppName, L"Screen AI Translator"));
    ui_->Get<Button>(L"Translate").Content(winrt::box_value(Tr(L"框选翻译", L"Region")));
    ui_->Get<Button>(L"ContinuousTranslate").Content(winrt::box_value(Tr(L"连续翻译", L"Continuous")));
    ui_->Get<Button>(L"TranslateFixed").Content(winrt::box_value(Tr(L"上次区域", L"Last Region")));
    ui_->Get<Button>(L"ClearConversation").Content(winrt::box_value(Tr(L"清空会话", L"Clear")));
    ui_->Get<TextBlock>(L"OpenSettingsLabel").Text(Tr(L"设置", L"Settings"));
    xaml::Automation::AutomationProperties::SetName(ui_->Get<Button>(L"OpenSettingsDrawer"),
                                                    Tr(L"设置", L"Settings"));

    ui_->Get<TextBlock>(L"SourceLangTitle").Text(Tr(L"识别语种", L"Source"));
    ui_->Get<TextBlock>(L"TargetLangTitle").Text(Tr(L"目标语言", L"Target"));
    ToolTipService::SetToolTip(ui_->Get<Button>(L"SwapLanguages"),
                               winrt::box_value(Tr(L"互换识别语种与目标语言", L"Swap source and target")));
    auto trace = ui_->Get<ToggleSwitch>(L"TraceEnabled");
    trace.OnContent(winrt::box_value(Tr(L"记录日志", L"Record Logs")));
    trace.OffContent(winrt::box_value(Tr(L"不记录日志", L"Logs Off")));
    auto exportBtn = ui_->Get<Button>(L"ExportLogs");
    exportBtn.Content(winrt::box_value(Tr(L"导出日志", L"Export Logs")));
    ToolTipService::SetToolTip(
        exportBtn, winrt::box_value(Tr(L"选择保存位置并导出最近 30 次翻译日志",
                                       L"Choose a folder to export up to 30 recent translation logs")));

    ui_->Get<TextBlock>(L"TextEmptyTitle")
        .Text(Tr(L"输入文字、添加图片，或使用上方框选翻译",
                 L"Enter text, add images, or capture a screen region above"));
    ui_->Get<TextBlock>(L"TextEmptyHint")
        .Text(Tr(L"已切换至单页工作台；识别语种与目标语言均可在上方自由选择与互换。",
                 L"Single-page workbench: choose or swap source and target languages above."));
    ui_->Get<TextBlock>(L"AddImageLabel").Text(Tr(L"添加图片", L"Add Image"));
    ui_->Get<TextBlock>(L"SendTextLabel").Text(Tr(L"翻译", L"Translate"));
    ui_->Get<Button>(L"RetryText").Content(winrt::box_value(Tr(L"重试", L"Retry")));
    ui_->Get<Button>(L"StopText").Content(winrt::box_value(Tr(L"停止", L"Stop")));

    ui_->Get<TextBlock>(L"SettingsDrawerTitle").Text(Tr(L"应用设置", L"Settings"));
    ToolTipService::SetToolTip(ui_->Get<Button>(L"CloseDrawer"),
                               winrt::box_value(Tr(L"收起设置", L"Collapse settings")));
    ui_->Get<TextBlock>(L"SettingsTab0Label").Text(Tr(L"常规与外观", L"General"));
    ui_->Get<TextBlock>(L"SettingsTab1Label").Text(Tr(L"模型连接", L"Connection"));

    ui_->Get<TextBlock>(L"StartupTitle").Text(Tr(L"开机自动启动", L"Launch on startup"));
    ui_->Get<TextBlock>(L"TrayTitle").Text(Tr(L"显示系统托盘图标", L"Show system tray icon"));
    ui_->Get<TextBlock>(L"UiLanguageTitle").Text(Tr(L"界面语言", L"Interface Language"));
    ui_->Get<TextBlock>(L"OcrModeTitle").Text(Tr(L"截图识别语种（OCR 引擎）", L"Capture OCR Language"));
    {
        auto ocr = ui_->Get<ComboBox>(L"OcrMode");
        const int idx = std::max(0, ocr.SelectedIndex());
        ocr.Items().Clear();
        for (int mode : kOcrSelectionModes)
            ocr.Items().Append(winrt::box_value(OcrLanguageMenuLabel(mode)));
        ocr.SelectedIndex(idx);
    }
    ui_->Get<TextBlock>(L"TraceHintText")
        .Text(Tr(L"开启“记录日志”后最多自动保留最近 30 次记录，点击主界面的“导出日志”可选择位置打包导出。",
                 L"When enabled, up to 30 recent traces are kept and can be exported from the top bar."));
    ui_->Get<TextBlock>(L"HotkeysSectionTitle").Text(Tr(L"快捷键", L"Hotkeys"));
    ui_->Get<TextBlock>(L"Hotkey0Label").Text(Tr(L"框选翻译", L"Region Translate"));
    ui_->Get<TextBlock>(L"Hotkey3Label").Text(Tr(L"连续翻译", L"Continuous"));
    ui_->Get<TextBlock>(L"Hotkey1Label").Text(Tr(L"翻译上次区域", L"Last Region"));
    ui_->Get<TextBlock>(L"Hotkey2Label").Text(Tr(L"打开设置", L"Open Settings"));
    for (auto hk : {L"Hotkey0", L"Hotkey1", L"Hotkey2", L"Hotkey3"})
        ui_->Get<TextBox>(hk).PlaceholderText(Tr(L"未设置", L"Not set"));
    ui_->Get<TextBlock>(L"HotkeysHintText")
        .Text(Tr(L"选中输入框后按下组合键，退格键清除。编辑期间暂停全部全局快捷键。",
                 L"Focus a field and press a key combo; Backspace clears. Global hotkeys pause while editing."));

    ui_->Get<TextBlock>(L"AppearanceSectionTitle").Text(Tr(L"译文外观与显示", L"Overlay Appearance"));
    ui_->Get<TextBlock>(L"PreviewTitle").Text(Tr(L"实时效果预览", L"Live Preview"));
    ui_->Get<TextBlock>(L"PreviewBgSample").Text(Tr(L"原文背景 Original Text Sample 123", L"Source Background Sample 123"));
    ui_->Get<TextBlock>(L"FontPreview").Text(Tr(L"译文将覆盖在此处  Aa 123", L"Translated overlay text  Aa 123"));
    ui_->Get<TextBlock>(L"FontTitle").Text(Tr(L"显示字体", L"Display Font"));
    ui_->Get<TextBlock>(L"FontNote").Text(Tr(L"设置覆盖译文与阅读面板的字体。", L"Font used for overlay blocks and reader view."));
    if (ui_->refreshFontItems)
        ui_->refreshFontItems();
    ui_->Get<TextBlock>(L"AutoFontTitle").Text(Tr(L"自动匹配原文字号", L"Auto-match source font size"));
    ui_->Get<TextBlock>(L"AutoFontNote").Text(Tr(L"开启后按画面中原始文字大小自动调整。", L"Automatically scales to the detected source text height."));
    ui_->Get<TextBlock>(L"FixedFontSizeLabel").Text(Tr(L"固定字号", L"Fixed Size"));
    ui_->Get<TextBlock>(L"MatchColorTitle").Text(Tr(L"自动匹配原文颜色", L"Auto-match source color"));
    ui_->Get<TextBlock>(L"MatchColorNote").Text(Tr(L"开启后自动识别原文配色并保证清晰对比度。", L"Samples source text colors with contrast protection."));
    ui_->Get<TextBlock>(L"FixedColorLabel").Text(Tr(L"选择固定文字颜色", L"Fixed Text Color"));
    for (size_t k = 0; k < ui_->colorLabels.size() && k < std::size(kTextColorPresets); ++k)
        ui_->colorLabels[k].Text(IsEnglishUi() ? kTextColorPresets[k].englishName : kTextColorPresets[k].name);
    ui_->Get<TextBlock>(L"OutlineTitle").Text(Tr(L"文字描边", L"Text Outline"));
    ui_->Get<TextBlock>(L"OutlineNote").Text(Tr(L"自动对比度轮廓，防止译文与复杂背景混淆。", L"Contrast outline for readability over busy backgrounds."));
    ui_->Get<ComboBoxItem>(L"Outline0").Content(winrt::box_value(Tr(L"无描边", L"None")));
    ui_->Get<ComboBoxItem>(L"Outline1").Content(winrt::box_value(Tr(L"清晰细边（推荐）", L"Fine (Recommended)")));
    ui_->Get<ComboBoxItem>(L"Outline2").Content(winrt::box_value(Tr(L"醒目粗边", L"Bold")));
    ui_->Get<ComboBoxItem>(L"Outline3").Content(winrt::box_value(Tr(L"柔和光晕", L"Soft Glow")));
    ui_->Get<TextBlock>(L"OpacityTitle").Text(Tr(L"背景遮盖程度", L"Backdrop Opacity"));
    ui_->Get<TextBlock>(L"OpacityNote").Text(Tr(L"数值越高对原图文字的遮盖越严实；100% 为完全不透明。", L"Higher values cover source text more solidly; 100% is opaque."));

    ui_->Get<TextBlock>(L"ConnCardTitle").Text(Tr(L"模型连接", L"Model Connection"));
    ui_->Get<TextBlock>(L"ConnCardNote").Text(Tr(L"文本翻译与截图翻译共用此连接。", L"Shared across text and screen translation."));
    {
        auto prov = ui_->Get<ComboBox>(L"Provider");
        const int idx = std::max(0, prov.SelectedIndex());
        prov.Items().Clear();
        for (const auto& preset : ProviderPresets())
            prov.Items().Append(winrt::box_value(PresetDisplayName(preset)));
        prov.SelectedIndex(idx);
        prov.Header(winrt::box_value(Tr(L"服务提供方", L"Provider")));
    }
    ui_->Get<ComboBox>(L"Model").Header(winrt::box_value(Tr(L"模型", L"Model")));
    ui_->Get<TextBox>(L"BaseUrl").Header(winrt::box_value(Tr(L"API 地址", L"API Base URL")));
    ui_->Get<PasswordBox>(L"Key").Header(winrt::box_value(Tr(L"API 密钥", L"API Key")));
    ui_->Get<TextBox>(L"ServiceRegion").Header(winrt::box_value(Tr(L"Azure 服务区域（可选）", L"Azure Service Region (Optional)")));
    ui_->Get<Button>(L"FetchModels").Content(winrt::box_value(Tr(L"获取模型列表", L"Fetch Models")));
    ui_->Get<Button>(L"TestApi").Content(winrt::box_value(Tr(L"测试 API", L"Test API")));
    ui_->Get<TextBlock>(L"ApiResult").Text(Tr(L"图片输入需要当前模型支持视觉识别。", L"Image input requires a vision-capable model."));
    ui_->Get<Expander>(L"AdvancedExpander").Header(winrt::box_value(Tr(L"高级连接设置", L"Advanced Connection Settings")));
    ui_->Get<NumberBox>(L"Timeout").Header(winrt::box_value(Tr(L"请求时限（秒）", L"Timeout (seconds)")));
    ui_->Get<ComboBox>(L"ProxyMode").Header(winrt::box_value(Tr(L"网络连接方式", L"Network Proxy")));
    ui_->Get<ComboBoxItem>(L"Proxy0").Content(winrt::box_value(Tr(L"系统代理", L"System Proxy")));
    ui_->Get<ComboBoxItem>(L"Proxy1").Content(winrt::box_value(Tr(L"直接连接", L"Direct")));
    ui_->Get<ComboBoxItem>(L"Proxy2").Content(winrt::box_value(Tr(L"自定义 HTTP 代理", L"Custom HTTP Proxy")));
    ui_->Get<TextBox>(L"ProxyAddress").Header(winrt::box_value(Tr(L"代理地址（主机:端口）", L"Proxy Address (host:port)")));
    ui_->Get<TextBox>(L"RequestParameters").Header(winrt::box_value(Tr(L"请求参数（JSON）", L"Request Parameters (JSON)")));
    ui_->Get<Button>(L"FormatRequestParameters").Content(winrt::box_value(Tr(L"格式化并校验 JSON", L"Format & Validate JSON")));
    ui_->Get<TextBlock>(L"AdvancedNote")
        .Text(Tr(L"默认关闭思考；参数定义以服务文档为准。密钥由 Windows 用户凭据保护。",
                 L"Thinking is off by default. Keys are protected by Windows user credentials."));

    ui_->Get<TextBlock>(L"Status").Text(Tr(L"修改设置后保存生效。", L"Save changes to take effect."));
    ui_->Get<Button>(L"Apply").Content(winrt::box_value(Tr(L"保存设置", L"Save")));
    ui_->Get<Button>(L"Close").Content(winrt::box_value(Tr(L"关闭", L"Close")));

    ui_->UpdateLanguageButtons(settings_);
    if (ui_->rebuildLanguagePickers)
        ui_->rebuildLanguagePickers();
    if (ui_->refreshPreview)
        ui_->refreshPreview();
    textPage_.ApplyUiLanguage();
}
void SettingsWindow::SelectSettingsTab(int tab) {
    const bool changed = settingsTab_ != tab;
    settingsTab_ = std::clamp(tab, 0, 1);
    const wchar_t* names[]{L"SettingsGeneral", L"SettingsConnection"};
    const wchar_t* labels[]{L"SettingsTab0Label", L"SettingsTab1Label"};
    const wchar_t* bars[]{L"SettingsTab0Bar", L"SettingsTab1Bar"};
    for (int i = 0; i < 2; ++i) {
        const bool active = i == settingsTab_;
        ui_->Get<StackPanel>(names[i]).Visibility(active ? xaml::Visibility::Visible
                                                         : xaml::Visibility::Collapsed);
        ui_->Get<Border>(bars[i]).Visibility(active ? xaml::Visibility::Visible
                                                    : xaml::Visibility::Collapsed);
        auto label = ui_->Get<TextBlock>(labels[i]);
        label.Foreground(ui_->ThemeBrush(active ? L"UiText" : L"UiSecondary"));
        label.FontWeight(active ? winrt::Microsoft::UI::Text::FontWeights::SemiBold()
                                : winrt::Microsoft::UI::Text::FontWeights::Normal());
    }
    SetHotkeyEditing(GetActiveWindow() == hwnd_ && ui_->FocusedHotkey());
    if (changed)
        ui_->Get<ScrollViewer>(L"PageScroll")
            .ChangeView(nullptr, winrt::box_value(0.0).as<winrt::Windows::Foundation::IReference<double>>(),
                        nullptr);
}
void SettingsWindow::SetHotkeyEditing(bool editing) {
    if (hotkeyEditing_ == editing)
        return;
    hotkeyEditing_ = editing;
    if (callbacks_.hotkeyEditing)
        callbacks_.hotkeyEditing(editing);
}
void SettingsWindow::UpdateTranslationMode() {
    if (!ui_)
        return;
    auto index = ui_->Get<ComboBox>(L"Provider").SelectedIndex();
    if (index >= 0) {
        auto id = ProviderPresets().at(index).id;
        const bool dedicated = std::string_view(id) == "deepl" || std::string_view(id) == "azure-translator";
        ui_->Get<TextBox>(L"ServiceRegion")
            .Visibility(std::string_view(id) == "azure-translator" ? xaml::Visibility::Visible
                                                                   : xaml::Visibility::Collapsed);
        ui_->Get<ComboBox>(L"Model").IsEnabled(!apiBusy_ && !dedicated);
        ui_->Get<Button>(L"FetchModels").IsEnabled(!apiBusy_ && !dedicated);
    }
    ui_->Get<TextBox>(L"ProxyAddress")
        .IsEnabled(!apiBusy_ && ui_->Get<ComboBox>(L"ProxyMode").SelectedIndex() == 2);
}
void SettingsWindow::Status(const std::wstring& text) {
    textPage_.Notify(text);
    if (ui_ && ui_->root)
        ui_->Get<TextBlock>(L"Status").Text(text);
}
void SettingsWindow::ApiBusy(bool busy) {
    apiBusy_ = busy;
    if (!ui_)
        return;
    for (auto name :
         {L"Provider", L"BaseUrl", L"Key", L"Model", L"Timeout", L"RequestParameters", L"FetchModels",
          L"TestApi", L"Apply", L"ServiceRegion", L"ProxyMode", L"ProxyAddress", L"FormatRequestParameters"})
        ui_->Get<Control>(name).IsEnabled(!busy);
    auto progress = ui_->Get<ProgressRing>(L"ApiProgress");
    progress.IsActive(busy);
    progress.Visibility(busy ? xaml::Visibility::Visible : xaml::Visibility::Collapsed);
    UpdateTranslationMode();
}
void SettingsWindow::InvalidateModels() {
    if (!ui_ || ui_->updating || apiBusy_)
        return;
    ui_->profiles[ui_->activeProvider].models.clear();
    auto model = ui_->Get<ComboBox>(L"Model");
    const auto current = Utf8(std::wstring(model.Text()));
    SettingsWindow::Impl::PopulateModels(model, {}, current);
    ui_->Get<TextBlock>(L"ApiResult")
        .Text(Tr(L"连接配置已改变，请输入模型名称或重新获取列表。",
                 L"Connection changed. Enter a model name or fetch the model list again."));
}
Settings SettingsWindow::ReadApi(bool requireModel) const {
    auto value = settings_;
    value.provider = ProviderPresets().at(ui_->Get<ComboBox>(L"Provider").SelectedIndex()).id;
    value.baseUrl = ui_->Text(L"BaseUrl");
    value.timeoutSeconds = ui_->Integer(L"Timeout");
    value.requestParameters = Utf8(ui_->Text(L"RequestParameters"));
    (void)ParseRequestParameters(value.requestParameters);
    value.ocrMode = OcrModeFromSelection(ui_->Get<ComboBox>(L"OcrMode").SelectedIndex());
    value.serviceRegion = Utf8(ui_->Text(L"ServiceRegion"));
    value.proxyMode = ui_->Get<ComboBox>(L"ProxyMode").SelectedIndex();
    value.proxyAddress = ui_->Text(L"ProxyAddress");
    // Translation always covers every recognized passage, so the switch that used to restrict it is gone.
    value.translateAll = true;
    auto model = ui_->Get<ComboBox>(L"Model");
    auto name = std::wstring(model.Text());
    if (name.empty() && model.SelectedItem())
        name = std::wstring(winrt::unbox_value<winrt::hstring>(model.SelectedItem()));
    if (value.provider == "deepl" || value.provider == "azure-translator")
        name = L"translate";
    if (name.empty() && requireModel)
        throw AppError("settings", TrU8("请选择或输入模型名称。", "Please select or enter a model name."));
    value.model = name.empty() ? "model-list" : Utf8(name);
    value.connectionProfiles = ui_->profiles;
    value.connectionProfiles[value.provider] = ui_->ReadConnection();
    value.connectionProfiles[value.provider].model = value.model;
    value.encryptedKey = value.connectionProfiles[value.provider].encryptedKey;
    return value;
}
void SettingsWindow::StartApi(bool fetch) {
    if (apiBusy_ || !callbacks_.api)
        return;
    auto value = ReadApi(!fetch);
    Secret secret{Utf8(std::wstring(ui_->Get<PasswordBox>(L"Key").Password()))};
    if (secret.value.empty())
        throw AppError("settings", TrU8("请先填写 API 密钥。", "Please enter your API key first."));
    ApiBusy(true);
    ui_->Get<TextBlock>(L"ApiResult")
        .Text(fetch ? Tr(L"正在获取模型列表…", L"Fetching model list...")
                    : Tr(L"正在进行连接和翻译自检…", L"Testing connection and translation..."));
    try {
        callbacks_.api(fetch, value, secret.value);
    } catch (...) {
        ApiFinished({}, Tr(L"请求未完成，请检查连接配置。", L"Request failed. Check connection settings."), false);
        throw;
    }
}
void SettingsWindow::ApiFinished(const std::vector<std::string>& models, const std::wstring& message,
                                 bool fetched) {
    if (!ui_)
        return;
    ApiBusy(false);
    if (fetched && !models.empty()) {
        ui_->profiles[ui_->activeProvider].models = models;
        settings_.connectionProfiles[ui_->activeProvider].models = models;
        auto model = ui_->Get<ComboBox>(L"Model");
        const auto previous = Utf8(std::wstring(model.Text()));
        SettingsWindow::Impl::PopulateModels(model, models, previous);
    }
    ui_->Get<TextBlock>(L"ApiResult").Text(message);
}
void SettingsWindow::Save() {
    if (apiBusy_)
        return;
    try {
        auto next = ReadApi(true);
        next.startup = ui_->On(L"Startup");
        next.tray = ui_->On(L"Tray");
        next.textCtrlEnter = false;
        next.uiLanguage = ui_->Get<ComboBox>(L"UiLanguage").SelectedIndex() == 1 ? "en" : "zh-CN";
        std::copy(std::begin(ui_->hotkeys), std::end(ui_->hotkeys), std::begin(next.hotkeys));
        next.ocrMode = OcrModeFromSelection(ui_->Get<ComboBox>(L"OcrMode").SelectedIndex());
        // Replacement in place is the only display mode now, so the stored value keeps it enabled.
        next.spatialOverlay = true;
        next.traceEnabled = ui_->On(L"TraceEnabled");
        next.font = ui_->ReadFont();
        next.matchTextColor = ui_->On(L"MatchTextColor");
        next.autoFont = ui_->On(L"AutoFont");
        next.fontSize =
            static_cast<float>(std::clamp(std::round(ui_->Get<Slider>(L"FontSizeSlider").Value()), 12.0, 48.0));
        next.textColor = ui_->selectedTextColor;
        const int outlinePreset = std::clamp(ui_->Get<ComboBox>(L"OutlinePreset").SelectedIndex(), 0, 3);
        next.outlineColorMode = 1;
        switch (outlinePreset) {
        case 0:
            next.outlineWidth = 0.0f;
            next.outlineStyle = 0;
            break;
        case 2:
            next.outlineWidth = 1.0f;
            next.outlineStyle = 0;
            break;
        case 3:
            next.outlineWidth = 1.2f;
            next.outlineStyle = 2;
            break;
        default:
            next.outlineWidth = 0.35f;
            next.outlineStyle = 0;
            break;
        }
        next.backgroundOpacity = static_cast<float>(
            std::clamp(std::round(ui_->Get<Slider>(L"OpacitySlider").Value()) / 100.0, 0.1, 1.0));
        ValidateSettings(next);
        SetUiLanguage(next.uiLanguage);
        Secret secret{Utf8(std::wstring(ui_->Get<PasswordBox>(L"Key").Password()))};
        auto error = callbacks_.apply
                         ? callbacks_.apply(next, secret.value)
                         : std::wstring(Tr(L"保存服务不可用。", L"Save handler unavailable."));
        if (!error.empty()) {
            Status(error);
            return;
        }
        settings_ = next;
        ApplyUiLanguage();
        if (callbacks_.uiLanguageChanged)
            callbacks_.uiLanguageChanged(settings_.uiLanguage);
        textPage_.UpdateConnection(settings_, secret.value);
        Status(Tr(L"设置已保存。关闭窗口后程序继续在后台运行。",
                  L"Settings saved. The app continues running in the background after closing."));
    } catch (const AppError& e) {
        Status(Wide(e.what()));
    } catch (...) {
        Status(Tr(L"请检查设置项是否合法。", L"Please check that all settings are valid."));
    }
}
LRESULT CALLBACK SettingsWindow::Proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto self = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (m == WM_NCCREATE) {
        self = static_cast<SettingsWindow*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        self->hwnd_ = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self)
        return DefWindowProcW(h, m, w, l);
    try {
        switch (m) {
        case WM_SIZE:
            self->Layout();
            return 0;
        case WM_ACTIVATE:
            self->SetHotkeyEditing(LOWORD(w) != WA_INACTIVE && self->ui_ && self->ui_->FocusedHotkey());
            break;
        case WM_SHOWWINDOW:
            if (!w)
                self->SetHotkeyEditing(false);
            break;
        case WM_APP + 43:
            if (self->ui_) {
                auto& ui = *self->ui_;
                if (ui.root.IsLoaded())
                    ui.island.NavigateFocus(xaml::Hosting::XamlSourceFocusNavigationRequest(
                        static_cast<xaml::Hosting::XamlSourceFocusNavigationReason>(w)));
                ui.focusPending = false;
            }
            return 0;
        case WM_APP + 44:
            if (self->ui_) {
                self->ui_->hotkeyFocusPending = false;
                self->SetHotkeyEditing(GetActiveWindow() == h && self->ui_->FocusedHotkey());
            }
            return 0;
        case TextTranslationPage::DispatchMessage:
            self->textPage_.Dispatch();
            return 0;
        case WM_GETMINMAXINFO: {
            auto info = reinterpret_cast<MINMAXINFO*>(l);
            auto dpi = GetDpiForWindow(h);
            info->ptMinTrackSize = {MulDiv(860, dpi, 96), MulDiv(580, dpi, 96)};
            return 0;
        }
        case WM_SETFOCUS:
            if (self->ui_ && self->ui_->root.IsLoaded())
                self->ui_->island.NavigateFocus(xaml::Hosting::XamlSourceFocusNavigationRequest(
                    xaml::Hosting::XamlSourceFocusNavigationReason::Restore));
            return 0;
        case WM_DPICHANGED: {
            auto r = reinterpret_cast<RECT*>(l);
            SetWindowPos(h, nullptr, r->left, r->top, Width(*r), Height(*r), SWP_NOZORDER | SWP_NOACTIVATE);
            self->UpdateIcons();
            self->Layout();
            return 0;
        }
        case WM_CLOSE: {
            RECT r{};
            GetWindowRect(h, &r);
            if (self->callbacks_.closed)
                self->callbacks_.closed(r, self->page_, self->settingsTab_);
            self->Close();
            return 0;
        }
        case WM_NCDESTROY:
            self->hwnd_ = nullptr;
            SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            break;
        }
    } catch (...) {
        self->Status(Tr(L"窗口操作未完成。", L"Window action could not be completed."));
    }
    return DefWindowProcW(h, m, w, l);
}
void SettingsWindow::SyncScreenLanguages(int ocrMode, const std::string& screenTargetLanguage) {
    settings_.ocrMode = ocrMode;
    settings_.screenTargetLanguage = screenTargetLanguage;
    settings_.textTargetLanguage = screenTargetLanguage;
    textPage_.SetTargetLanguage(screenTargetLanguage);
    if (ui_ && ui_->root) {
        ui_->updating = true;
        ui_->Get<ComboBox>(L"OcrMode").SelectedIndex(OcrSelectionFromMode(ocrMode));
        ui_->updating = false;
        ui_->UpdateLanguageButtons(settings_);
    }
}
} // namespace sat
