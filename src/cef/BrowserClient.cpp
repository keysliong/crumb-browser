#include "cef/BrowserClient.h"

#include <QByteArray>
#include <QDir>
#include <QFileInfo>
#include <QKeySequence>
#include <QMetaObject>
#include <algorithm>
#include <iterator>

#include "cef/CefRuntime.h"
#include "rewind/RewindManager.h"
#include "downloads/DownloadManager.h"
#include "include/cef_command_ids.h"
#include "include/cef_image.h"
#include "ui/BrowserView.h"
#include "ui/NativeWindow.h"

namespace crumb {

namespace {
QString qs(const CefString& s) { return QString::fromStdWString(s.ToWString()); }

// Получает картинку иконки сайта и отдаёт её вкладке как data:-URL.
class FaviconCallback final : public CefDownloadImageCallback {
 public:
  explicit FaviconCallback(std::shared_ptr<ViewLink> link) : link_(std::move(link)) {}
  void OnDownloadImageFinished(const CefString&, int, CefRefPtr<CefImage> image) override {
    if (!image || image->IsEmpty()) return;
    int w = 0, h = 0;
    CefRefPtr<CefBinaryValue> png = image->GetAsPNG(2.0f, true, w, h);
    if (!png || png->GetSize() == 0) return;
    QByteArray bytes(int(png->GetSize()), Qt::Uninitialized);
    png->GetData(bytes.data(), bytes.size(), 0);
    const QString url = QStringLiteral("data:image/png;base64,") + QString::fromLatin1(bytes.toBase64());
    BrowserClient::postToView(link_, [url](BrowserView* v) { v->setFaviconFromCef(url); });
  }

 private:
  std::shared_ptr<ViewLink> link_;
  IMPLEMENT_REFCOUNTING(FaviconCallback);
};

// Настоящее всплывающее окно (window.open с размерами): вход через Google / GitHub,
// оплата, OAuth. Таким окнам нужен window.opener — они возвращают результат
// открывшей странице, поэтому вкладкой их открывать нельзя.
class PopupClient final : public CefClient, public CefLifeSpanHandler, public CefDisplayHandler {
 public:
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }

  bool OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int, const CefString& target_url, const CefString&,
                     WindowOpenDisposition disposition, bool, const CefPopupFeatures&, CefWindowInfo&,
                     CefRefPtr<CefClient>&, CefBrowserSettings&, CefRefPtr<CefDictionaryValue>&, bool*) override {
    if (disposition == CEF_WOD_NEW_POPUP) return false;   // вложенный попап — тоже окном
    CefRuntime::instance()->notifyStrayUrl(qs(target_url));   // ссылка из попапа — вкладкой Crumb
    return true;
  }
  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    CefRuntime::instance()->browserCreated();
    CefRuntime::instance()->trackBrowser(browser, true);   // закроется при выходе из Crumb
  }
  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
    CefRuntime::instance()->trackBrowser(browser, false);
    CefRuntime::instance()->browserClosed();
  }

 private:
  IMPLEMENT_REFCOUNTING(PopupClient);
};
}  // namespace

template <class F>
void BrowserClient::postToView(const std::shared_ptr<ViewLink>& link, F&& fn) {
  std::lock_guard lock(link->mutex);
  if (!link->view) return;
  // QPointer создаётся под замком: пока он держится, деструктор BrowserView
  // не может пройти. Дальше QPointer сам обнулится, если вид удалят до вызова.
  QPointer<BrowserView> view = link->view;
  QMetaObject::invokeMethod(
      link->view, [view, fn = std::forward<F>(fn)]() mutable {
        if (view) fn(view.data());
      },
      Qt::QueuedConnection);
}

bool BrowserClient::OnBeforePopup(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, int,
                                  const CefString& target_url, const CefString&,
                                  CefLifeSpanHandler::WindowOpenDisposition disposition, bool, const CefPopupFeatures&,
                                  CefWindowInfo& windowInfo, CefRefPtr<CefClient>& client, CefBrowserSettings&,
                                  CefRefPtr<CefDictionaryValue>&, bool*) {
  // window.open / вход через Google и т.п. — вкладкой Crumb, но это то самое окно,
  // которое создал сайт: связь window.opener сохраняется, вход работает.
  const QString target = qs(target_url);
  if ((disposition == CEF_WOD_NEW_POPUP || disposition == CEF_WOD_NEW_FOREGROUND_TAB ||
       disposition == CEF_WOD_NEW_WINDOW) &&
      prepareAdoption(windowInfo, client, target, false))
    return false;
  // Запасной путь: настоящее окно Chrome-стиля со связью window.opener.
  if (disposition == CEF_WOD_NEW_POPUP) {
    windowInfo.runtime_style = CEF_RUNTIME_STYLE_CHROME;
    client = new PopupClient();
    return false;
  }
  // Обычные ссылки «в новой вкладке» — вкладкой Crumb.
  const QString url = qs(target_url);
  const bool background = disposition == CEF_WOD_NEW_BACKGROUND_TAB;
  toView([url, background](BrowserView* v) { v->handlePopup(url, background); });
  return true;
}

void BrowserClient::OnAfterCreated(CefRefPtr<CefBrowser> browser) {
  CefRuntime::instance()->browserCreated();
  CefRuntime::instance()->trackBrowser(browser, true);
  const auto hwnd = (quintptr)browser->GetHost()->GetWindowHandle();
  {
    // Вкладка, которая примет это окно, может ещё не существовать — запомним.
    std::lock_guard lock(link_->mutex);
    if (!link_->view) {
      link_->pending = browser;
      link_->pendingHwnd = hwnd;
    }
  }
  toView([browser, hwnd](BrowserView* v) { v->attachBrowser(browser, hwnd); });
}

void BrowserClient::OnBeforeClose(CefRefPtr<CefBrowser> browser) {
  CefRuntime::instance()->trackBrowser(browser, false);
  toView([](BrowserView* v) { v->detachBrowser(); });
  CefRuntime::instance()->browserClosed();
}

void BrowserClient::OnAddressChange(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame,
                                    const CefString& url) {
  if (!frame->IsMain()) return;
  const QString u = qs(url);
  toView([u](BrowserView* v) { v->setUrlFromCef(u); });
}

void BrowserClient::OnTitleChange(CefRefPtr<CefBrowser>, const CefString& title) {
  const QString t = qs(title);
  toView([t](BrowserView* v) { v->setTitleFromCef(t); });
}

void BrowserClient::OnLoadingProgressChange(CefRefPtr<CefBrowser>, double progress) {
  toView([progress](BrowserView* v) { v->setProgressFromCef(progress); });
}

void BrowserClient::OnFaviconURLChange(CefRefPtr<CefBrowser> browser,
                                       const std::vector<CefString>& icon_urls) {
  if (icon_urls.empty()) {
    toView([](BrowserView* v) { v->setFaviconFromCef(QString()); });
    return;
  }
  browser->GetHost()->DownloadImage(icon_urls.front(), true, 32, false, new FaviconCallback(link_));
}

void BrowserClient::OnLoadEnd(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int httpStatusCode) {
  // Rewind: снимок страницы после загрузки (только главный фрейм и удачный ответ).
  if (frame->IsMain() && httpStatusCode >= 200 && httpStatusCode < 400)
    RewindManager::instance()->onPageLoaded(browser);
}

void BrowserClient::OnLoadingStateChange(CefRefPtr<CefBrowser>, bool isLoading, bool canGoBack,
                                         bool canGoForward) {
  toView([=](BrowserView* v) { v->setLoadingStateFromCef(isLoading, canGoBack, canGoForward); });
}

namespace {
// Код клавиши Windows → клавиша Qt (для сравнения с сочетаниями из настроек).
int qtKeyFromVk(int vk) {
  if (vk >= 'A' && vk <= 'Z') return Qt::Key_A + (vk - 'A');
  if (vk >= '0' && vk <= '9') return Qt::Key_0 + (vk - '0');
  if (vk >= 0x70 && vk <= 0x87) return Qt::Key_F1 + (vk - 0x70);   // F1…F24
  switch (vk) {
    case 0x09: return Qt::Key_Tab;
    case 0x0D: return Qt::Key_Return;
    case 0x1B: return Qt::Key_Escape;
    case 0x20: return Qt::Key_Space;
    case 0x21: return Qt::Key_PageUp;
    case 0x22: return Qt::Key_PageDown;
    case 0x23: return Qt::Key_End;
    case 0x24: return Qt::Key_Home;
    case 0x25: return Qt::Key_Left;
    case 0x26: return Qt::Key_Up;
    case 0x27: return Qt::Key_Right;
    case 0x28: return Qt::Key_Down;
    case 0x2D: return Qt::Key_Insert;
    case 0x2E: return Qt::Key_Delete;
    case 0xBA: return Qt::Key_Semicolon;
    case 0xBB: return Qt::Key_Equal;
    case 0xBC: return Qt::Key_Comma;
    case 0xBD: return Qt::Key_Minus;
    case 0xBE: return Qt::Key_Period;
    case 0xBF: return Qt::Key_Slash;
    case 0xDB: return Qt::Key_BracketLeft;
    case 0xDD: return Qt::Key_BracketRight;
    default: return 0;
  }
}
}  // namespace

bool BrowserClient::OnPreKeyEvent(CefRefPtr<CefBrowser>, const CefKeyEvent& e, CefEventHandle,
                                  bool*) {
  if (e.type != KEYEVENT_RAWKEYDOWN) return false;
  const bool ctrl = e.modifiers & EVENTFLAG_CONTROL_DOWN;
  const bool alt = e.modifiers & EVENTFLAG_ALT_DOWN;
  const bool shift = e.modifiers & EVENTFLAG_SHIFT_DOWN;
  const int vk = e.windows_key_code;

  // Сочетания из настроек (их можно переназначить) — работают и в странице.
  if (const int key = qtKeyFromVk(vk)) {
    Qt::KeyboardModifiers mods;
    if (ctrl) mods |= Qt::ControlModifier;
    if (alt) mods |= Qt::AltModifier;
    if (shift) mods |= Qt::ShiftModifier;
    const QString seq = QKeySequence(QKeyCombination(mods, Qt::Key(key))).toString(QKeySequence::PortableText);
    const QString action = CefRuntime::instance()->actionForShortcut(seq);
    if (!action.isEmpty()) {
      toView([action](BrowserView* v) { emit v->shortcutTriggered(action); });
      return true;
    }
  }
  // Запасные сочетания для адресной строки, как в Chrome.
  constexpr int kF6 = 0x75;
  if ((alt && vk == 'D') || (!ctrl && !alt && vk == kF6)) {
    toView([](BrowserView* v) { emit v->addressFocusRequested(); });
    return true;
  }
  return false;
}

namespace {
// Пакет расширения (.crx) из Chrome Web Store — его ставит сам Chromium.
bool isExtensionPackage(CefRefPtr<CefDownloadItem> item) {
  const QString mime = QString::fromStdWString(item->GetMimeType().ToWString());
  const QString url = QString::fromStdWString(item->GetURL().ToWString());
  return mime == QLatin1String("application/x-chrome-extension") || url.contains(QLatin1String(".crx")) ||
         url.contains(QLatin1String("/crx/"));
}
}  // namespace

void BrowserClient::OnDownloadUpdated(CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem> item,
                                      CefRefPtr<CefDownloadItemCallback> callback) {
  if (!item || !item->IsValid() || isExtensionPackage(item)) return;
  DownloadInfo d;
  d.cefId = item->GetId();
  d.path = qs(item->GetFullPath());
  d.name = d.path.isEmpty() ? qs(item->GetSuggestedFileName()) : QFileInfo(d.path).fileName();
  d.url = qs(item->GetOriginalUrl());
  d.received = item->GetReceivedBytes();
  d.total = item->GetTotalBytes();
  d.speed = item->GetCurrentSpeed();
  d.percent = item->GetPercentComplete();
  d.state = item->IsComplete() ? "done"
          : item->IsCanceled() ? "canceled"
          : item->IsInterrupted() ? "failed"
          : item->IsPaused() ? "paused" : "progress";
  d.started = QDateTime::currentDateTime();
  DownloadManager::instance()->update(d, callback);
}

bool BrowserClient::OnConsoleMessage(CefRefPtr<CefBrowser> browser, cef_log_severity_t level, const CefString& message,
                                     const CefString& source, int line) {
  const QString m = qs(message);
  if (m.startsWith(QLatin1String("CRUMB_RW")) && RewindManager::instance()->handleConsole(browser, m)) return true;
  if (!m.startsWith(QLatin1String("CRUMB_"))) {
    // Предупреждения и ошибки страниц — в журнал (если включён в настройках).
    if (level >= LOGSEVERITY_WARNING) CefRuntime::instance()->logConsole(int(level), m, qs(source), line);
    return false;
  }
  toView([m](BrowserView* v) { emit v->consoleMessage(m); });
  return true;
}

bool BrowserClient::OnBeforeDownload(CefRefPtr<CefBrowser>, CefRefPtr<CefDownloadItem> item,
                                     const CefString& suggested_name,
                                     CefRefPtr<CefBeforeDownloadCallback> callback) {
  if (item && isExtensionPackage(item)) return false;   // установку расширения ведёт Chromium
  QString dir;
  bool ask = false;
  CefRuntime::instance()->downloads(&dir, &ask);
  const QString name = qs(suggested_name);
  if (ask || dir.isEmpty()) {
    callback->Continue(CefString(name.toStdWString()), true);   // диалог «Сохранить как»
  } else {
    // Не перезаписываем: «файл.zip» → «файл (1).zip».
    const QFileInfo fi(name);
    QString path = QDir(dir).filePath(name);
    for (int i = 1; QFileInfo::exists(path) && i < 1000; ++i)
      path = QDir(dir).filePath(QStringLiteral("%1 (%2)%3").arg(fi.completeBaseName()).arg(i)
                                    .arg(fi.suffix().isEmpty() ? QString() : "." + fi.suffix()));
    QDir().mkpath(dir);
    callback->Continue(CefString(QDir::toNativeSeparators(path).toStdWString()), false);
  }
  return true;
}

namespace {
// Схемы служебных страниц Chromium. about:blank и about:srcdoc нужны сайтам — их не трогаем.
bool isSystemUrl(const QString& u) {
  const QString l = u.toLower();
  if (l.startsWith(QLatin1String("about:")))
    return !(l.startsWith(QLatin1String("about:blank")) || l.startsWith(QLatin1String("about:srcdoc")));
  return l.startsWith(QLatin1String("chrome://")) || l.startsWith(QLatin1String("chrome-untrusted://")) ||
         l.startsWith(QLatin1String("chrome-search://")) || l.startsWith(QLatin1String("edge://")) ||
         l.startsWith(QLatin1String("brave://")) || l.startsWith(QLatin1String("opera://")) ||
         l.startsWith(QLatin1String("vivaldi://"));
}
}  // namespace

CefResourceRequestHandler::ReturnValue BrowserClient::OnBeforeResourceLoad(CefRefPtr<CefBrowser>,
                                                                          CefRefPtr<CefFrame>,
                                                                          CefRefPtr<CefRequest> request,
                                                                          CefRefPtr<CefCallback>) {
  CefRequest::HeaderMap headers;
  request->GetHeaderMap(headers);
  bool changed = false;
  for (auto it = headers.begin(); it != headers.end();) {
    const QString name = QString::fromStdWString(it->first.ToWString());
    if (name.startsWith(QLatin1String("sec-fetch-"), Qt::CaseInsensitive)) {
      it = headers.erase(it);
      changed = true;
    } else {
      ++it;
    }
  }
  if (changed) request->SetHeaderMap(headers);
  return RV_CONTINUE;
}

bool BrowserClient::OnBeforeBrowse(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame> frame, CefRefPtr<CefRequest> request,
                                   bool user_gesture, bool) {
  const QString url = qs(request->GetURL());
  // Ссылки на приложения (tg://resolve…, mailto:, steam://…). Chrome показывает для них
  // своё окно «Открыть приложение?», но во встроенном Chromium оно не появляется —
  // спрашиваем сами (окно Crumb) и открываем через Windows.
  const QString scheme = url.section(':', 0, 0).toLower();
  static const QStringList web = {"http", "https", "file", "data", "blob", "about", "javascript", "filesystem",
                                  "ws", "wss", "chrome-extension", "devtools", "view-source", "chrome",
                                  "chrome-untrusted", "chrome-search", "edge", "brave", "opera", "vivaldi"};
  if (!scheme.isEmpty() && !web.contains(scheme)) {
    if (frame->IsMain() || user_gesture)
      toView([url](BrowserView* v) { emit v->externalProtocolRequested(url); });
    return true;
  }
  if (!isSystemUrl(url)) return false;
  if (frame->IsMain()) toView([url](BrowserView* v) { emit v->systemPageBlocked(url); });
  return true;   // отменить переход
}

void BrowserClient::OnBeforeContextMenu(CefRefPtr<CefBrowser>, CefRefPtr<CefFrame>, CefRefPtr<CefContextMenuParams>,
                                        CefRefPtr<CefMenuModel> model) {
  static const int hidden[] = {
      IDC_CONTENT_CONTEXT_OPENLINKNEWWINDOW, IDC_CONTENT_CONTEXT_OPENLINKOFFTHERECORD,
      IDC_CONTENT_CONTEXT_OPENLINKWITH, IDC_CONTENT_CONTEXT_OPENLINKINPROFILE,
      IDC_CONTENT_CONTEXT_OPENLINKBOOKMARKAPP, IDC_CONTENT_CONTEXT_OPENLINKSPLITVIEW,
      IDC_CONTENT_CONTEXT_SEARCHLENSFORIMAGE, IDC_CONTENT_CONTEXT_GLICSHAREIMAGE,
      IDC_CONTENT_CONTEXT_SEARCHLENSFORVIDEOFRAME, IDC_CONTENT_CONTEXT_TRANSLATE,
      IDC_CONTENT_CONTEXT_PARTIAL_TRANSLATE, IDC_CONTENT_CONTEXT_LANGUAGE_SETTINGS,
      IDC_CONTENT_CONTEXT_OPEN_IN_READING_MODE, IDC_CONTENT_CONTEXT_LENS_REGION_SEARCH,
      IDC_CONTENT_CONTEXT_WEB_REGION_SEARCH, IDC_CONTENT_CONTEXT_GENERATEPASSWORD,
      IDC_CONTENT_CONTEXT_SHOWALLSAVEDPASSWORDS, IDC_CONTENT_CONTEXT_ADD_A_NOTE,
      IDC_CONTENT_CONTEXT_LENS_OVERLAY, IDC_CONTENT_CONTEXT_USE_PASSKEY_FROM_ANOTHER_DEVICE,
      IDC_CONTENT_CONTEXT_LISTEN_TO_THIS_PAGE, IDC_CONTENT_CONTEXT_INSPECTELEMENT_WITH_GEMINI,
      IDC_CONTENT_CONTEXT_VIEWPAGEINFO, IDC_CONTENT_CONTEXT_VIEWFRAMEINFO,
      IDC_ROUTE_MEDIA, IDC_SEND_TAB_TO_SELF, IDC_QRCODE_GENERATOR};
  for (int i = int(model->GetCount()) - 1; i >= 0; --i) {
    const int id = model->GetCommandIdAt(size_t(i));
    bool remove = std::find(std::begin(hidden), std::end(hidden), id) != std::end(hidden);
    // «Открыть с помощью…» (приложения) и подменю без команды (Отправить на устройства и т.п.)
    if (id >= IDC_CONTENT_CONTEXT_OPEN_WITH1 && id < IDC_CONTENT_CONTEXT_OPEN_WITH1 + 100) remove = true;
    if (model->GetTypeAt(size_t(i)) == MENUITEMTYPE_SUBMENU && id < 0) remove = true;
    if (remove) model->RemoveAt(size_t(i));
  }
  // Лишние разделители: в начале, в конце и подряд.
  for (int i = int(model->GetCount()) - 1; i >= 0; --i) {
    const bool sep = model->GetTypeAt(size_t(i)) == MENUITEMTYPE_SEPARATOR;
    const bool last = i == int(model->GetCount()) - 1;
    if (sep && (i == 0 || last || model->GetTypeAt(size_t(i - 1)) == MENUITEMTYPE_SEPARATOR)) model->RemoveAt(size_t(i));
  }
}

void BrowserClient::OnFindResult(CefRefPtr<CefBrowser>, int, int count, const CefRect&, int active, bool finalUpdate) {
  toView([=](BrowserView* v) { emit v->findResult(count, active, finalUpdate); });
}

bool BrowserClient::prepareAdoption(CefWindowInfo& info, CefRefPtr<CefClient>& client, const QString& url,
                                    bool devtools) {
  QRect r;
  quintptr parent = 0;
  {
    std::lock_guard lock(link_->mutex);
    if (!link_->view) return false;
    r = link_->rect;
    parent = link_->parentWindow;
  }
  if (!parent || r.width() < 2 || r.height() < 2) return false;
  auto nl = std::make_shared<ViewLink>();
  nl->rect = r;
  nl->parentWindow = parent;
  if (native::usesHost()) {
    nl->host = native::childHost(parent, r, false);   // покажет вкладка, когда примет окно
    info.SetAsChild((CefWindowHandle)nl->host, CefRect(0, 0, r.width(), r.height()));
  } else {
    info.SetAsChild((CefWindowHandle)parent, CefRect(r.x(), r.y(), r.width(), r.height()));
  }
  info.runtime_style = CEF_RUNTIME_STYLE_CHROME;
  client = new BrowserClient(nl);
  const int token = BrowserView::registerAdoption(nl);
  toView([token, url, devtools](BrowserView* v) { emit v->adoptRequested(token, url, devtools); });
  return true;
}

void BrowserClient::openDevTools(CefRefPtr<CefBrowser> browser, const CefPoint& at, bool toggle) {
  CefRefPtr<CefBrowserHost> host = browser->GetHost();
  if (host->HasDevTools()) {
    // Уже открыты (вкладкой): F12 закрывает, «Просмотреть код» — показывает элемент.
    if (toggle) host->CloseDevTools();
    else host->ShowDevTools(CefWindowInfo(), nullptr, CefBrowserSettings(), at);
    return;
  }
  CefWindowInfo info;
  CefRefPtr<CefClient> client;
  if (!prepareAdoption(info, client, QString(), true)) client = nullptr;
  host->ShowDevTools(info, client, CefBrowserSettings(), at);
}

bool BrowserClient::OnContextMenuCommand(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame>,
                                         CefRefPtr<CefContextMenuParams> params, int command_id, EventFlags) {
  if (command_id != IDC_CONTENT_CONTEXT_INSPECTELEMENT) return false;
  openDevTools(browser, CefPoint(params->GetXCoord(), params->GetYCoord()), false);
  return true;
}

bool BrowserClient::OnChromeCommand(CefRefPtr<CefBrowser> browser, int id, cef_window_open_disposition_t) {
  // DevTools (F12, Ctrl+Shift+I/J/C) — вкладкой Crumb, а не отдельным окном Chromium.
  if (id == IDC_DEV_TOOLS || id == IDC_DEV_TOOLS_CONSOLE || id == IDC_DEV_TOOLS_DEVICES ||
      id == IDC_DEV_TOOLS_INSPECT || id == IDC_DEV_TOOLS_TOGGLE) {
    openDevTools(browser, CefPoint(), id == IDC_DEV_TOOLS || id == IDC_DEV_TOOLS_TOGGLE);
    return true;
  }
  if (id == IDC_FOCUS_LOCATION) {
    toView([](BrowserView* v) { emit v->addressFocusRequested(); });
    return true;
  }
  // Поиск по странице — своя панель Crumb вместо панели Chrome.
  if (id == IDC_FIND || id == IDC_FIND_NEXT || id == IDC_FIND_PREVIOUS) {
    toView([id](BrowserView* v) { emit v->chromeCommand(id); });
    return true;
  }
  // Команды вкладок и окон выполняет интерфейс Crumb, а не Chromium.
  const bool ours = id == IDC_NEW_TAB || id == IDC_NEW_WINDOW || id == IDC_NEW_INCOGNITO_WINDOW ||
                    id == IDC_CLOSE_TAB || id == IDC_CLOSE_WINDOW || id == IDC_EXIT ||
                    id == IDC_SELECT_NEXT_TAB || id == IDC_SELECT_PREVIOUS_TAB ||
                    (id >= IDC_SELECT_TAB_0 && id <= IDC_SELECT_LAST_TAB) ||
                    id == IDC_DUPLICATE_TAB || id == IDC_RESTORE_TAB || id == IDC_NEW_TAB_TO_RIGHT;
  if (!ours) return false;
  toView([id](BrowserView* v) { emit v->chromeCommand(id); });
  return true;
}

}  // namespace crumb
