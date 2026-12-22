#include "MainWindow.h"

#include "AboutDialog.h"
#include "IndexPanel.h"
#include "RefreshButton.h"
#include "SettingsDialog.h"
#include "StockDetailDialog.h"
#include "Skin.h"
#include "StockListWidget.h"
#include "Theme.h"

#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QGridLayout>
#include <QLabel>
#include <QMenuBar>
#include <QMessageBox>
#include <QScreen>
#include <QSessionManager>
#include <QStatusBar>
#include <QSystemTrayIcon>
#include <QTime>
#include <QTimer>
#include <QToolBar>
#include <QUrl>

namespace {
constexpr int kDefaultWidth = 680;
constexpr int kDefaultHeight = 860;
constexpr int kMinWidth = 360;
constexpr int kMinHeight = 360;

QString marketOfExchange(const QString &exchange)
{
    if (exchange == QLatin1String("KS"))
        return QStringLiteral("KOSPI");
    if (exchange == QLatin1String("KQ"))
        return QStringLiteral("KOSDAQ");
    return {};
}
} // namespace

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , m_service(new StockService(this))
    , m_finance(new FinanceService(this))
{
    m_settings.load();

    buildUi();
    buildMenus();
    buildTray();

    connect(m_service, &StockService::indexesUpdated, this, &MainWindow::onIndexes);
    connect(m_service, &StockService::stocksUpdated, this, &MainWindow::onStocks);
    connect(m_service, &StockService::quoteFailed, this, &MainWindow::onQuoteFailed);
    connect(m_service, &StockService::allQuotesFinished, this, &MainWindow::onCycleFinished);

    connect(&m_refreshTimer, &QTimer::timeout, this, &MainWindow::refreshNow);
    m_countdownTimer.setInterval(1000);
    connect(&m_countdownTimer, &QTimer::timeout, this, &MainWindow::updateStatus);
    m_geometryTimer.setSingleShot(true);
    m_geometryTimer.setInterval(800);
    connect(&m_geometryTimer, &QTimer::timeout, this, [this] {
        captureGeometry();
        m_settings.save();
    });

    // 프로그램 종료/로그오프 시에도 위치가 저장되도록
    connect(qApp, &QCoreApplication::aboutToQuit, this, [this] {
        captureGeometry();
        m_settings.save();
        if (m_tray)
            m_tray->hide();
    });
    // Windows 로그오프/종료 때는 트레이로 숨기지 않고 실제로 종료
    connect(qApp, &QGuiApplication::commitDataRequest, this, [this](QSessionManager &) {
        m_quitting = true;
    }, Qt::DirectConnection);
    // 운영체제가 보낸 종료 요청(macOS Dock의 [종료], 로그아웃 등)도 실제로 종료
    qApp->installEventFilter(this);

    applyRuntimeSettings();
    updateWindowTitle();
}

void MainWindow::buildUi()
{
    auto *central = new QWidget(this);
    auto *grid = new QGridLayout(central);
    grid->setContentsMargins(8, 8, 8, 8);
    grid->setHorizontalSpacing(8);
    grid->setVerticalSpacing(8);

    m_kospiPanel = new IndexPanel(QStringLiteral("KOSPI"), tr("코스피"), central);
    m_kosdaqPanel = new IndexPanel(QStringLiteral("KOSDAQ"), tr("코스닥"), central);
    m_kospiList = new StockListWidget(central);
    m_kosdaqList = new StockListWidget(central);
    m_kospiList->setPeer(m_kosdaqList);
    m_kosdaqList->setPeer(m_kospiList);

    grid->addWidget(m_kospiPanel, 0, 0);
    grid->addWidget(m_kosdaqPanel, 0, 1);
    grid->addWidget(new ListFrame(m_kospiList, central), 1, 0);
    grid->addWidget(new ListFrame(m_kosdaqList, central), 1, 1);
    // 좌우 같은 폭, 위(지수):아래(종목) = 1:3
    grid->setColumnStretch(0, 1);
    grid->setColumnStretch(1, 1);
    grid->setRowStretch(0, 1);
    grid->setRowStretch(1, 3);

    setCentralWidget(central);
    setMinimumSize(kMinWidth, kMinHeight);

    m_statusLabel = new QLabel(this);
    statusBar()->addWidget(m_statusLabel, 1);
    statusBar()->addPermanentWidget(new QLabel(tr("데이터: 네이버 금융"), this));
    auto *versionLabel = new QLabel(QStringLiteral("v%1").arg(AboutDialog::version()), this);
    versionLabel->setToolTip(tr("버전 정보 보기 (도움말 → 버전 정보)"));
    versionLabel->setCursor(Qt::PointingHandCursor);
    versionLabel->installEventFilter(this);
    m_versionLabel = versionLabel;
    statusBar()->addPermanentWidget(versionLabel);

    // 지수 패널: 더블클릭 → 지수 상세 창, 오른쪽 클릭 → 메뉴
    for (IndexPanel *p : {m_kospiPanel, m_kosdaqPanel}) {
        connect(p, &IndexPanel::detailRequested, this, &MainWindow::openDetail);
        connect(p, &IndexPanel::openRequested, this, [this](const QString &code) { openInBrowser(code, true); });
    }

    for (StockListWidget *list : {m_kospiList, m_kosdaqList}) {
        connect(list, &StockListWidget::detailRequested, this, &MainWindow::openDetail);
        connect(list, &StockListWidget::openRequested, this, [this](const QString &code) { openInBrowser(code, false); });
        connect(list, &StockListWidget::removeRequested, this, &MainWindow::removeStock);
        connect(list, &StockListWidget::manageRequested, this, [this] { openSettings(true); });
    }
}

void MainWindow::buildMenus()
{
    // 메뉴 막대와 트레이 메뉴에서 같이 쓰는 동작
    m_refreshAction = new QAction(tr("지금 새로고침"), this);
    m_refreshAction->setIconText(tr("실시간 갱신")); // 메뉴 막대 버튼에 표시되는 글자
    m_refreshAction->setShortcut(QKeySequence::Refresh);
    m_refreshAction->setToolTip(tr("누르면 지금 바로 코스피·코스닥과 종목 시세를 다시 받아옵니다. (F5)"));
    connect(m_refreshAction, &QAction::triggered, this, [this] {
        m_manualRefresh = true; // 직접 누른 갱신은 끝나면 버튼을 반짝여서 알려준다
        refreshNow();
    });

    m_quitAction = new QAction(tr("종료"), this);
    m_quitAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Q")));
    m_quitAction->setMenuRole(QAction::QuitRole);
    connect(m_quitAction, &QAction::triggered, this, &MainWindow::quitApp);

    m_prefsAction = new QAction(tr("환경설정..."), this);
    m_prefsAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+,")));
    m_prefsAction->setMenuRole(QAction::PreferencesRole);
    connect(m_prefsAction, &QAction::triggered, this, [this] { openSettings(false); });

    m_manageAction = new QAction(tr("종목 추가/관리..."), this);
    m_manageAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+N")));
    connect(m_manageAction, &QAction::triggered, this, [this] { openSettings(true); });

    QMenu *fileMenu = menuBar()->addMenu(tr("파일(&F)"));
    fileMenu->addAction(m_refreshAction);
    fileMenu->addSeparator();
    fileMenu->addAction(m_quitAction);

    QMenu *setMenu = menuBar()->addMenu(tr("설정(&S)"));
    setMenu->addAction(m_prefsAction);
    setMenu->addAction(m_manageAction);
    setMenu->addSeparator();

    QMenu *skinMenu = setMenu->addMenu(tr("스킨"));
    auto *skinGroup = new QActionGroup(this);
    skinGroup->setExclusive(true);
    m_darkAction = skinMenu->addAction(Skin::displayName(Skin::Mode::Dark));
    m_lightAction = skinMenu->addAction(Skin::displayName(Skin::Mode::Light));
    for (QAction *a : {m_darkAction, m_lightAction}) {
        a->setCheckable(true);
        skinGroup->addAction(a);
    }
    m_darkAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+D")));
    m_lightAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+Shift+L")));
    connect(m_darkAction, &QAction::triggered, this, [this] { setSkin(Skin::toString(Skin::Mode::Dark)); });
    connect(m_lightAction, &QAction::triggered, this, [this] { setSkin(Skin::toString(Skin::Mode::Light)); });

    m_onTopAction = setMenu->addAction(tr("항상 위에 표시"));
    m_onTopAction->setCheckable(true);
    m_onTopAction->setShortcut(QKeySequence(QStringLiteral("Ctrl+T")));
    connect(m_onTopAction, &QAction::toggled, this, [this](bool on) {
        m_settings.alwaysOnTop = on;
        setAlwaysOnTop(on);
        captureGeometry();
        m_settings.save();
    });

    // 메뉴 막대 오른쪽 끝: [⟳ 실시간 갱신] 버튼 (누를 때마다 즉시 갱신)
#ifdef Q_OS_MACOS
    // macOS는 메뉴가 화면 맨 위 시스템 메뉴 막대로 가서 구석에 버튼을 둘 수 없다
    // → 창 위쪽 얇은 막대의 오른쪽 끝에 둔다
    QToolBar *refreshBar = addToolBar(tr("실시간 갱신"));
    refreshBar->setObjectName(QStringLiteral("RefreshBar"));
    refreshBar->setMovable(false);
    refreshBar->setFloatable(false);
    refreshBar->toggleViewAction()->setVisible(false);
    auto *spacer = new QWidget(refreshBar);
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    refreshBar->addWidget(spacer);
    m_refreshButton = new RefreshButton(refreshBar);
    m_refreshButton->setDefaultAction(m_refreshAction);
    refreshBar->addWidget(m_refreshButton);
#else
    m_refreshButton = new RefreshButton(menuBar());
    m_refreshButton->setDefaultAction(m_refreshAction);
    menuBar()->setCornerWidget(m_refreshButton, Qt::TopRightCorner);
#endif

    QMenu *helpMenu = menuBar()->addMenu(tr("도움말(&H)"));
    helpMenu->addAction(tr("홈페이지 (GitHub)"), this, [] {
        QDesktopServices::openUrl(QUrl(AboutDialog::homepage()));
    });
    helpMenu->addSeparator();
    QAction *about = helpMenu->addAction(tr("버전 정보"), this, &MainWindow::showAbout);
    about->setMenuRole(QAction::AboutRole);
}

// ── 트레이 아이콘 ──

void MainWindow::buildTray()
{
    m_trayMenu = new QMenu(this);
    m_showHideAction = m_trayMenu->addAction(tr("창 보이기"), this, &MainWindow::toggleVisible);
    QFont bold = m_showHideAction->font();
    bold.setBold(true);
    m_showHideAction->setFont(bold);
    m_trayMenu->addSeparator();
    m_trayMenu->addAction(m_refreshAction);
    m_trayMenu->addAction(m_manageAction);
    m_trayMenu->addAction(m_prefsAction);
    QMenu *skinMenu = m_trayMenu->addMenu(tr("스킨"));
    skinMenu->addAction(m_darkAction);
    skinMenu->addAction(m_lightAction);
    m_trayMenu->addAction(m_onTopAction);
    m_trayMenu->addSeparator();
    m_trayMenu->addAction(m_quitAction);
    connect(m_trayMenu, &QMenu::aboutToShow, this, [this] {
        const bool shown = isVisible() && !isMinimized();
        m_showHideAction->setText(shown ? tr("창 숨기기") : tr("창 보이기"));
    });

    m_tray = new QSystemTrayIcon(QApplication::windowIcon(), this);
    m_tray->setContextMenu(m_trayMenu);
    m_tray->setToolTip(QStringLiteral("StockInfo"));
    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason reason) {
        // 왼쪽 클릭: 창 보이기/숨기기 (오른쪽 클릭은 메뉴)
        if (reason == QSystemTrayIcon::Trigger)
            toggleVisible();
    });
    connect(m_tray, &QSystemTrayIcon::messageClicked, this, &MainWindow::showFromTray);
}

bool MainWindow::trayActive() const
{
    return m_tray && m_tray->isVisible() && QSystemTrayIcon::isSystemTrayAvailable();
}

void MainWindow::showFromTray()
{
    if (isMinimized())
        setWindowState(windowState() & ~Qt::WindowMinimized);
    show();
    raise();
    activateWindow();
}

void MainWindow::hideToTray()
{
    m_geometryTimer.stop();
    captureGeometry();
    hide();

    // 처음 한 번만 "트레이에서 실행 중" 안내
    if (!m_settings.trayNoticeShown && m_tray) {
        m_tray->showMessage(tr("StockInfo가 트레이에서 실행 중입니다"),
                            tr("시세는 계속 갱신됩니다. 아이콘을 클릭하면 창이 다시 열리고, "
                               "끝내려면 오른쪽 클릭 → [종료]를 누르세요."),
                            QApplication::windowIcon(), 6000);
        m_settings.trayNoticeShown = true;
    }
    m_settings.save();
}

void MainWindow::toggleVisible()
{
    if (isVisible() && !isMinimized())
        hideToTray();
    else
        showFromTray();
}

void MainWindow::quitApp()
{
    m_quitting = true;
    close();
}

void MainWindow::applyRuntimeSettings()
{
    Skin::apply(Skin::fromString(m_settings.skin));
    m_darkAction->setChecked(Skin::current() == Skin::Mode::Dark);
    m_lightAction->setChecked(Skin::current() == Skin::Mode::Light);

    m_kospiList->setListFontSize(m_settings.listFontSize);
    m_kosdaqList->setListFontSize(m_settings.listFontSize);
    rebuildLists();
    m_kospiList->recolor();
    m_kosdaqList->recolor();

    {
        const QSignalBlocker block(m_onTopAction);
        m_onTopAction->setChecked(m_settings.alwaysOnTop);
    }
    setAlwaysOnTop(m_settings.alwaysOnTop);

    m_tray->setVisible(m_settings.showTrayIcon && QSystemTrayIcon::isSystemTrayAvailable());

    m_service->setPriceSource(StockService::priceSourceFromString(m_settings.priceSource));
    m_finance->setDartKey(m_settings.dartApiKey);
    m_refreshTimer.setInterval(m_settings.refreshSeconds * 1000);
    refreshNow();
    m_countdownTimer.start();
}

void MainWindow::rebuildLists()
{
    QList<StockEntry> kospi, kosdaq;
    for (const StockEntry &e : std::as_const(m_settings.stocks)) {
        if (e.market == QLatin1String("KOSDAQ"))
            kosdaq.append(e);
        else
            kospi.append(e);
    }
    m_kospiList->setStocks(kospi);
    m_kosdaqList->setStocks(kosdaq);
}

void MainWindow::refreshNow()
{
    // 타이머 재시작 (수동 새로고침 후에도 주기 유지)
    m_refreshTimer.start();

    if (m_service->pendingQuoteRequests() > 0)
        return; // 이전 요청이 아직 진행 중

    m_cycleErrors.clear();
    m_refreshButton->setBusy(true); // 받는 동안 ⟳ 회전
    m_service->fetchIndexes();

    QStringList codes;
    for (const StockEntry &e : std::as_const(m_settings.stocks))
        codes << e.code;
    if (!codes.isEmpty())
        m_service->fetchStocks(codes);

    updateStatus();
}

void MainWindow::onIndexes(const QList<Quote> &quotes)
{
    for (const Quote &q : quotes) {
        if (q.code == QLatin1String("KOSPI")) {
            m_kospiQuote = q;
            m_kospiPanel->setQuote(q);
        } else if (q.code == QLatin1String("KOSDAQ")) {
            m_kosdaqQuote = q;
            m_kosdaqPanel->setQuote(q);
        }
        // 지수 상세 창도 실시간으로 갱신
        m_lastQuotes.insert(q.code, q);
        if (StockDetailDialog *d = m_details.value(q.code))
            d->updateQuote(q);
    }
    updateWindowTitle();
}

void MainWindow::onStocks(const QList<Quote> &quotes)
{
    // 실제 상장 시장과 등록된 시장이 다르면 올바른 목록으로 옮기고 종목명도 최신으로 갱신
    bool changed = false;
    bool marketChanged = false;
    for (const Quote &q : quotes) {
        for (StockEntry &e : m_settings.stocks) {
            if (e.code != q.code)
                continue;
            const QString market = marketOfExchange(q.exchange);
            if (!market.isEmpty() && market != e.market) {
                e.market = market;
                changed = marketChanged = true;
            }
            if (!q.name.isEmpty() && q.name != e.name) {
                e.name = q.name;
                changed = true;
            }
        }
    }
    if (marketChanged)
        rebuildLists();
    if (changed) {
        captureGeometry();
        m_settings.save();
    }

    for (const Quote &q : quotes) {
        if (m_kospiList->hasCode(q.code))
            m_kospiList->updateQuote(q);
        else if (m_kosdaqList->hasCode(q.code))
            m_kosdaqList->updateQuote(q);

        // 열려 있는 상세 창도 실시간으로 갱신
        m_lastQuotes.insert(q.code, q);
        if (StockDetailDialog *d = m_details.value(q.code))
            d->updateQuote(q);
    }
}

void MainWindow::openDetail(const QString &code)
{
    // 이미 열려 있으면 앞으로
    if (StockDetailDialog *d = m_details.value(code)) {
        if (d->isMinimized())
            d->setWindowState(d->windowState() & ~Qt::WindowMinimized);
        d->show();
        d->raise();
        d->activateWindow();
        return;
    }

    const bool isIndex = (code == QLatin1String("KOSPI") || code == QLatin1String("KOSDAQ"));
    QString name = code;
    QString market = isIndex ? code : QStringLiteral("KOSPI");
    if (code == QLatin1String("KOSPI"))
        name = tr("코스피");
    else if (code == QLatin1String("KOSDAQ"))
        name = tr("코스닥");
    for (const StockEntry &e : std::as_const(m_settings.stocks)) {
        if (e.code == code) {
            name = e.name.isEmpty() ? code : e.name;
            market = e.market;
            break;
        }
    }

    auto *dlg = new StockDetailDialog(m_service, m_finance, code, name, market, isIndex, this);
    m_details.insert(code, dlg);
    connect(dlg, &QObject::destroyed, this, [this, code] { m_details.remove(code); });
    if (m_lastQuotes.contains(code))
        dlg->updateQuote(m_lastQuotes.value(code));
    dlg->show();
    dlg->raise();
    dlg->activateWindow();
}

void MainWindow::onQuoteFailed(const QString &message, bool isIndex)
{
    m_cycleErrors << message;
    if (isIndex) {
        m_kospiPanel->setStale(true);
        m_kosdaqPanel->setStale(true);
    }
}

void MainWindow::onCycleFinished()
{
    const bool ok = m_cycleErrors.isEmpty();
    if (ok)
        m_lastUpdate = QTime::currentTime().toString(QStringLiteral("HH:mm:ss"));
    m_refreshButton->setBusy(false);
    if (m_manualRefresh || !ok)
        m_refreshButton->flash(ok); // 직접 누른 갱신 완료(파랑) / 실패(빨강) 표시
    m_manualRefresh = false;
    updateStatus();
}

void MainWindow::updateStatus()
{
    QString text;
    if (!m_lastUpdate.isEmpty())
        text = tr("마지막 갱신 %1").arg(m_lastUpdate);
    else
        text = tr("불러오는 중…");

    if (m_service->pendingQuoteRequests() > 0) {
        text += tr("  ·  갱신 중…");
    } else if (m_refreshTimer.isActive()) {
        const int sec = qMax(0, (m_refreshTimer.remainingTime() + 999) / 1000);
        text += tr("  ·  %1초 후 갱신 (주기 %2초)").arg(sec).arg(m_settings.refreshSeconds);
    }

    if (!m_cycleErrors.isEmpty())
        text += QStringLiteral("  ·  ⚠ ") + m_cycleErrors.last();

    const int count = int(m_settings.stocks.size());
    text += tr("  ·  종목 %1개").arg(count);
    m_statusLabel->setText(text);
}

void MainWindow::updateWindowTitle()
{
    auto part = [](const QString &name, const Quote &q) {
        if (q.price.isEmpty())
            return name;
        return QStringLiteral("%1 %2 %3%")
            .arg(name, q.price, Theme::arrow(q.direction) + QString::number(qAbs(q.rate), 'f', 2));
    };
    setWindowTitle(QStringLiteral("%1 · %2 - %3")
                       .arg(part(tr("코스피"), m_kospiQuote), part(tr("코스닥"), m_kosdaqQuote), tr("주식 정보")));

    // 트레이 아이콘에 마우스를 올리면 지수 표시
    if (m_tray) {
        m_tray->setToolTip(QStringLiteral("StockInfo\n%1\n%2")
                               .arg(part(tr("코스피"), m_kospiQuote), part(tr("코스닥"), m_kosdaqQuote)));
    }
}

void MainWindow::openSettings(bool focusSearch)
{
    // 트레이 메뉴에서 열 때는 창부터 띄운다 (대화상자는 메인 창 기준으로 표시)
    if (!isVisible() || isMinimized())
        showFromTray();

    // 이미 열려 있으면 앞으로 가져오기
    if (m_settingsDialog) {
        m_settingsDialog->raise();
        m_settingsDialog->activateWindow();
        if (focusSearch)
            m_settingsDialog->focusSearch();
        return;
    }

    // exec() 대신 open()을 사용: 중첩 이벤트 루프 없이 창 모달로 표시
    auto *dlg = new SettingsDialog(m_settings, m_service, this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    m_settingsDialog = dlg;

    auto apply = [this, dlg] {
        dlg->applyTo(m_settings);
        captureGeometry();
        m_settings.save();
        applyRuntimeSettings();
    };
    connect(dlg, &SettingsDialog::applyRequested, this, apply);
    connect(dlg, &QDialog::accepted, this, apply);

    if (focusSearch)
        dlg->focusSearch();
    dlg->open();
}

void MainWindow::removeStock(const QString &code)
{
    for (int i = 0; i < m_settings.stocks.size(); ++i) {
        if (m_settings.stocks[i].code != code)
            continue;
        const QString name = m_settings.stocks[i].name.isEmpty() ? code : m_settings.stocks[i].name;
        if (QMessageBox::question(this, tr("종목 삭제"), tr("'%1' 종목을 목록에서 삭제할까요?").arg(name))
            != QMessageBox::Yes)
            return;
        m_settings.stocks.removeAt(i);
        captureGeometry();
        m_settings.save();
        rebuildLists();
        updateStatus();
        return;
    }
}

void MainWindow::openInBrowser(const QString &code, bool isIndex)
{
    const QString url = isIndex
        ? QStringLiteral("https://finance.naver.com/sise/sise_index.naver?code=%1").arg(code)
        : QStringLiteral("https://finance.naver.com/item/main.naver?code=%1").arg(code);
    QDesktopServices::openUrl(QUrl(url));
}

void MainWindow::showAbout()
{
    // 창 모달로 표시 (exec()의 중첩 이벤트 루프 없이)
    auto *dlg = new AboutDialog(this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->open();
}

bool MainWindow::eventFilter(QObject *obj, QEvent *ev)
{
    // 상태 표시줄의 버전 글자를 클릭하면 버전 정보 창
    if (obj == m_versionLabel && ev->type() == QEvent::MouseButtonRelease) {
        showAbout();
        return true;
    }
    if (obj == qApp) {
        // 운영체제의 종료 요청 → 트레이로 숨기지 않고 실제로 종료
        if (ev->type() == QEvent::Quit)
            m_quitting = true;
#ifdef Q_OS_MACOS
        // Dock 아이콘을 누르면 트레이로 숨긴 창을 다시 띄운다
        if (ev->type() == QEvent::ApplicationActivate && !isVisible())
            QTimer::singleShot(0, this, &MainWindow::showFromTray);
#endif
    }
    return QMainWindow::eventFilter(obj, ev);
}

void MainWindow::setSkin(const QString &skin)
{
    m_settings.skin = skin;
    Skin::apply(Skin::fromString(skin));
    m_kospiList->recolor();
    m_kosdaqList->recolor();
    captureGeometry();
    m_settings.save();
}

void MainWindow::setAlwaysOnTop(bool on)
{
    if (bool(windowFlags() & Qt::WindowStaysOnTopHint) == on)
        return;
    const bool visible = isVisible();
    const bool maximized = isMaximized();
    const QRect normal = maximized ? normalGeometry() : geometry();
    // setWindowFlag는 창을 숨기므로 다시 표시하면서 위치를 복원한다
    setWindowFlag(Qt::WindowStaysOnTopHint, on);
    if (visible) {
        setGeometry(normal);
        if (maximized)
            showMaximized();
        else
            show();
    }
}

// ── 창 위치/크기 저장/복원 ──

void MainWindow::restoreAndShow()
{
    const QRect r = m_settings.windowRect;
    bool usable = false;
    if (r.width() >= kMinWidth && r.height() >= kMinHeight) {
        // 제목 표시줄이 어느 모니터에든 충분히 보이는 경우에만 저장된 위치 사용
        const QRect titleBar(r.left(), r.top() - 30, r.width(), 60);
        for (QScreen *s : QGuiApplication::screens()) {
            const QRect inter = s->availableGeometry().intersected(titleBar);
            if (inter.width() >= 100 && inter.height() >= 20) {
                usable = true;
                break;
            }
        }
    }

    if (usable) {
        setGeometry(r);
    } else {
        resize(kDefaultWidth, kDefaultHeight);
        if (QScreen *s = QGuiApplication::primaryScreen()) {
            const QRect avail = s->availableGeometry();
            QSize sz = size().boundedTo(avail.size() - QSize(40, 80));
            resize(sz);
            move(avail.center() - QPoint(sz.width() / 2, sz.height() / 2));
        }
    }

    if (m_settings.windowMaximized)
        showMaximized();
    else
        show();
    m_restored = true;
}

void MainWindow::captureGeometry()
{
    if (!m_restored)
        return;
    m_settings.windowMaximized = isMaximized();
    const QRect g = isMaximized() || isMinimized() ? normalGeometry() : geometry();
    if (g.isValid())
        m_settings.windowRect = g;
}

void MainWindow::scheduleGeometrySave()
{
    if (m_restored)
        m_geometryTimer.start();
}

void MainWindow::moveEvent(QMoveEvent *e)
{
    QMainWindow::moveEvent(e);
    scheduleGeometrySave();
}

void MainWindow::resizeEvent(QResizeEvent *e)
{
    QMainWindow::resizeEvent(e);
    scheduleGeometrySave();
}

void MainWindow::changeEvent(QEvent *e)
{
    QMainWindow::changeEvent(e);
    if (e->type() == QEvent::WindowStateChange) {
        scheduleGeometrySave();
        // 최소화 → 트레이로 숨기기 (설정 시)
        if (isMinimized() && m_settings.minimizeToTray && trayActive()) {
            QTimer::singleShot(0, this, [this] {
                if (isMinimized())
                    hideToTray();
            });
        }
    }
}

void MainWindow::closeEvent(QCloseEvent *e)
{
    // 닫기(X) → 트레이로 숨기기 (설정 시). [종료] 메뉴나 로그오프 때는 실제로 종료.
    if (!m_quitting && m_settings.closeToTray && trayActive()) {
        e->ignore();
        hideToTray();
        return;
    }

    m_geometryTimer.stop();
    captureGeometry();
    m_settings.save();
    QMainWindow::closeEvent(e);
    if (e->isAccepted()) {
        if (m_tray)
            m_tray->hide();
        // 창이 없어도 트레이로 계속 실행되도록 quitOnLastWindowClosed를 끄므로 직접 종료
        QTimer::singleShot(0, qApp, &QCoreApplication::quit);
    }
}
