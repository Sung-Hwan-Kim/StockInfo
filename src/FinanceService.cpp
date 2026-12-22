#include "FinanceService.h"

#include <QBuffer>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QStandardPaths>
#include <QThread>
#include <QUrl>
#include <QUrlQuery>
#include <QXmlStreamReader>

// 고유번호 목록이 ZIP으로만 제공된다. Qt에는 공개된 ZIP 클래스가 없어 내부 클래스를 쓴다
#include <QtCore/private/qzipreader_p.h>

const char FinanceService::kDartHomepage[] = "https://opendart.fss.or.kr/";

namespace {

const char kNaverUrl[] = "https://m.stock.naver.com/api/stock/";
const char kDartUrl[] = "https://opendart.fss.or.kr/api/";

constexpr int kTimeoutMs = 15000;
constexpr qint64 kReuseMs = 30 * 60 * 1000;          // 재무 정보 다시 받기까지
constexpr qint64 kCorpRetryMs = 24 * 60 * 60 * 1000; // 목록에 없는 종목이면 하루에 한 번만 다시 받기
constexpr qint64 kMaxCorpXmlBytes = 200 * 1024 * 1024;
constexpr int kMinCorpCodes = 1000;                  // 상장사는 수천 곳. 이보다 적으면 온전한 목록이 아니다

const QLocale &krLocale()
{
    static const QLocale l(QLocale::Korean, QLocale::SouthKorea);
    return l;
}

// "1,338,734" / "-325" / "5,913원" / "3.19%" → 숫자. "-", "N/A"는 nullopt
std::optional<double> number(const QJsonValue &v)
{
    if (v.isDouble())
        return v.toDouble();
    QString s = v.toString();
    s.remove(QLatin1Char(','));
    s.remove(QStringLiteral("원"));
    s.remove(QLatin1Char('%'));
    bool ok = false;
    const double d = s.trimmed().toDouble(&ok);
    return ok ? std::optional<double>(d) : std::nullopt;
}

// 69,446,350,000,000 → "69조 4,463억", 적자는 앞에 "-"
QString wonText(const std::optional<double> &won, const QString &currency = QStringLiteral("KRW"))
{
    if (!won)
        return QStringLiteral("-");
    const qint64 eok = qRound64(qAbs(*won) / 1e8);
    const qint64 jo = eok / 10000;
    const qint64 rest = eok % 10000;
    QString s;
    if (jo > 0)
        s = krLocale().toString(jo) + QStringLiteral("조");
    if (rest > 0 || jo == 0)
        s += (s.isEmpty() ? QString() : QStringLiteral(" ")) + krLocale().toString(rest) + QStringLiteral("억");
    if (*won < 0 && eok > 0)
        s.prepend(QLatin1Char('-'));
    if (currency != QLatin1String("KRW"))
        s += QLatin1Char(' ') + currency;
    return s;
}

// "202609" → "26.09"
QString shortPeriod(const QString &yyyymm)
{
    return yyyymm.mid(2, 2) + QLatin1Char('.') + yyyymm.mid(4, 2);
}

// "202609" → 2026 * 12 + 8
int monthIndex(const QString &yyyymm)
{
    return yyyymm.left(4).toInt() * 12 + yyyymm.mid(4, 2).toInt() - 1;
}

// 네이버 재무 표 하나 (연간 또는 분기)
struct FinanceTable
{
    QStringList periods; // 실적이 확정된 기간만, 오래된 것부터 ("202512", ...)
    QHash<QString, QJsonObject> rows;

    explicit FinanceTable(const QByteArray &json)
    {
        const QJsonObject fi = QJsonDocument::fromJson(json).object().value(QLatin1String("financeInfo")).toObject();
        for (const QJsonValue &v : fi.value(QLatin1String("trTitleList")).toArray()) {
            const QJsonObject t = v.toObject();
            const QString key = t.value(QLatin1String("key")).toString();
            // isConsensus "Y"는 증권사 추정치
            if (key.size() == 6 && t.value(QLatin1String("isConsensus")).toString() == QLatin1String("N"))
                periods << key;
        }
        periods.sort();
        for (const QJsonValue &v : fi.value(QLatin1String("rowList")).toArray()) {
            const QJsonObject r = v.toObject();
            rows.insert(r.value(QLatin1String("title")).toString(), r.value(QLatin1String("columns")).toObject());
        }
    }

    // 여러 기간의 합 (억원 → 원). 하나라도 비어 있으면 nullopt
    std::optional<double> sum(const QString &title, const QStringList &keys) const
    {
        const QJsonObject cols = rows.value(title);
        double total = 0;
        for (const QString &k : keys) {
            const auto v = number(cols.value(k).toObject().value(QLatin1String("value")));
            if (!v)
                return std::nullopt;
            total += *v;
        }
        return keys.isEmpty() ? std::nullopt : std::optional<double>(total * 1e8);
    }
};

} // namespace

std::optional<double> FinanceInfo::controllingRatio() const
{
    if (!equity || !controllingEquity || *equity <= 0 || *controllingEquity <= 0)
        return std::nullopt;
    return qMin(1.0, *controllingEquity / *equity); // 비지배지분이 마이너스면 1을 넘을 수 있다
}

std::optional<double> FinanceInfo::controllingRevenue() const
{
    const auto ratio = controllingRatio();
    if (!revenue || !ratio)
        return std::nullopt;
    return *revenue * *ratio;
}

FinanceService::FinanceService(QObject *parent)
    : QObject(parent)
    , m_nam(new QNetworkAccessManager(this))
{
}

void FinanceService::setDartKey(const QString &key)
{
    const QString k = key.trimmed();
    if (k == m_dartKey)
        return;
    m_dartKey = k;
    ++m_keyRevision;
    // 이전 인증키로 진행 중이던 조회는 버린다
    m_jobs.clear();
    m_corpWaiters.clear();
    m_corpDownloading = false;
    m_loadedAt.clear();
    emit dartKeyChanged();
}

QNetworkReply *FinanceService::get(const QString &url, bool dart)
{
    QNetworkRequest req{QUrl(url)};
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("Mozilla/5.0 (StockInfo Qt viewer)"));
    req.setTransferTimeout(kTimeoutMs);
    req.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    if (dart) // 주소에 인증키가 들어 있으므로 다른 서버로는 넘기지 않는다
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    return m_nam->get(req);
}

// ── 조회 순서: 네이버(분기, 연간, 배당) → DART 고유번호 → DART 재무상태표 ──

void FinanceService::fetch(const QString &code)
{
    if (code.isEmpty() || m_jobs.contains(code))
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_loadedAt.contains(code) && now - m_loadedAt.value(code) < kReuseMs)
        return;

    auto job = std::make_shared<Job>();
    job->info.code = code;
    job->info.dart = m_dartKey.isEmpty() ? DartState::NoKey : DartState::Loading;
    m_jobs.insert(code, job);
    if (!m_infos.contains(code))
        m_infos.insert(code, job->info);

    const QString base = QString::fromLatin1(kNaverUrl) + QString::fromLatin1(QUrl::toPercentEncoding(code));
    const QList<QPair<QString, QByteArray Job::*>> parts = {{QStringLiteral("/finance/quarter"), &Job::quarter},
                                                           {QStringLiteral("/finance/annual"), &Job::annual},
                                                           {QStringLiteral("/integration"), &Job::integration}};
    job->pending = int(parts.size());
    for (const auto &part : parts) {
        QNetworkReply *reply = get(base + part.first, false);
        connect(reply, &QNetworkReply::finished, this, [this, reply, job, target = part.second] {
            reply->deleteLater();
            if (reply->error() == QNetworkReply::NoError)
                (*job).*target = reply->readAll();
            else
                ++job->failures;
            if (--job->pending == 0 && isCurrent(job))
                onNaverFinished(job);
        });
    }
}

void FinanceService::publish(const JobPtr &job)
{
    m_infos.insert(job->info.code, job->info);
    emit updated(job->info.code);
}

void FinanceService::finish(const JobPtr &job, DartState state)
{
    const QString code = job->info.code;
    job->info.dart = state;
    m_jobs.remove(code);
    // 실패한 조회는 상세 창을 다시 열 때 다시 시도한다
    if (job->failures == 0 && (state == DartState::Ok || state == DartState::NoData || state == DartState::NoKey))
        m_loadedAt.insert(code, QDateTime::currentMSecsSinceEpoch());
    publish(job);
}

void FinanceService::onNaverFinished(const JobPtr &job)
{
    QStringList periods;
    int fiscalMonth = 12;
    parseIntegration(job->integration, job->info);
    parseIncome(job->quarter, job->annual, job->info, periods, fiscalMonth);
    job->info.loading = false;
    job->info.failed = job->failures > 0;

    if (m_dartKey.isEmpty()) {
        finish(job, DartState::NoKey);
        return;
    }
    if (job->info.isFund || periods.isEmpty()) {
        finish(job, job->failures > 0 ? DartState::Failed : DartState::NoData);
        return;
    }
    job->reports = reportsFor(periods, fiscalMonth);
    publish(job); // 매출/이익/배당 먼저 표시
    startDart(job);
}

void FinanceService::startDart(const JobPtr &job)
{
    loadCorpCache();
    if (!corpCodeOf(job->info.code).isEmpty()) {
        requestBalance(job, 0);
        return;
    }
    // 새로 상장한 종목일 수 있으므로 목록을 다시 받아 본다
    if (!m_corpDownloading && QDateTime::currentMSecsSinceEpoch() - m_corpLoadedAt < kCorpRetryMs) {
        finish(job, DartState::NoData);
        return;
    }
    m_corpWaiters.append(job);
    if (!m_corpDownloading)
        downloadCorpCodes();
}

void FinanceService::requestBalance(const JobPtr &job, int index)
{
    if (index >= job->reports.size()) {
        finish(job, DartState::NoData);
        return;
    }
    const Report r = job->reports.at(index);
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("crtfc_key"), QString::fromLatin1(QUrl::toPercentEncoding(m_dartKey)));
    q.addQueryItem(QStringLiteral("corp_code"), corpCodeOf(job->info.code));
    q.addQueryItem(QStringLiteral("bsns_year"), QString::number(r.year));
    q.addQueryItem(QStringLiteral("reprt_code"), r.code);
    q.addQueryItem(QStringLiteral("fs_div"), r.consolidated ? QStringLiteral("CFS") : QStringLiteral("OFS"));
    QNetworkReply *reply = get(QString::fromLatin1(kDartUrl) + QStringLiteral("fnlttSinglAcntAll.json?")
                                   + q.toString(QUrl::FullyEncoded), true);
    connect(reply, &QNetworkReply::finished, this, [this, reply, job, index, r] {
        reply->deleteLater();
        if (!isCurrent(job))
            return;
        if (reply->error() != QNetworkReply::NoError) {
            finish(job, DartState::Failed); // errorString()에는 인증키가 든 주소가 있어 쓰지 않는다
            return;
        }
        job->info.consolidated = r.consolidated;
        const DartState state = parseBalance(reply->readAll(), r.period, job->info);
        if (state == DartState::NoData)
            requestBalance(job, index + 1); // 아직 공시 전이거나 연결 재무제표가 없는 회사
        else
            finish(job, state);
    });
}

// 최근 결산월부터 차례로, 연결 → 개별 순서로 찾는다
QVector<FinanceService::Report> FinanceService::reportsFor(const QStringList &periods, int fiscalMonth)
{
    QVector<Report> list;
    for (qsizetype i = periods.size() - 1; i >= 0 && i >= periods.size() - 3; --i) {
        const int year = periods.at(i).left(4).toInt();
        const int month = periods.at(i).mid(4, 2).toInt();
        const int elapsed = (month - fiscalMonth + 12) % 12; // 회계연도가 시작되고 지난 개월 수 (0 = 결산월)
        QString code;
        switch (elapsed) {
        case 0: code = QStringLiteral("11011"); break;
        case 3: code = QStringLiteral("11013"); break;
        case 6: code = QStringLiteral("11012"); break;
        case 9: code = QStringLiteral("11014"); break;
        default: continue;
        }
        // 12월 결산이 아니면 사업연도가 시작 연도인지 끝 연도인지 알 수 없어 늦은 쪽부터 확인한다
        // (엉뚱한 해의 보고서는 parseBalance()가 접수일로 걸러 낸다)
        const int endYear = month > fiscalMonth ? year + 1 : year;
        const QVector<int> years = fiscalMonth == 12 ? QVector<int>{year} : QVector<int>{endYear, endYear - 1};
        for (int y : years)
            for (bool consolidated : {true, false})
                list.append({periods.at(i), y, code, consolidated});
    }
    return list;
}

// ── 네이버 응답 ──

void FinanceService::parseIncome(const QByteArray &quarterJson, const QByteArray &annualJson, FinanceInfo &info,
                                 QStringList &periods, int &fiscalMonth)
{
    const FinanceTable quarter(quarterJson);
    const FinanceTable annual(annualJson);
    if (!annual.periods.isEmpty())
        fiscalMonth = annual.periods.last().mid(4, 2).toInt();
    periods = quarter.periods.isEmpty() ? annual.periods : quarter.periods;

    const QString kRevenue = QStringLiteral("매출액");
    const QString kNet = QStringLiteral("당기순이익");

    // 이어지는 최근 4분기
    QStringList last4 = quarter.periods.mid(qMax<qsizetype>(0, quarter.periods.size() - 4));
    if (last4.size() != 4 || monthIndex(last4.last()) - monthIndex(last4.first()) != 9)
        last4.clear();
    const QStringList lastYear = annual.periods.isEmpty() ? QStringList() : QStringList{annual.periods.last()};

    // 매출이 있는 쪽을 우선하고, 매출과 이익은 항상 같은 기간으로 맞춘다
    const FinanceTable *table = nullptr;
    QStringList keys;
    for (const QString &title : {kRevenue, kNet}) {
        if (table)
            break;
        if (quarter.sum(title, last4)) {
            table = &quarter;
            keys = last4;
            info.incomePeriod = QStringLiteral("최근 4분기 합계(~%1)").arg(shortPeriod(last4.last()));
        } else if (annual.sum(title, lastYear)) {
            table = &annual;
            keys = lastYear;
            info.incomePeriod = QStringLiteral("%1 연간").arg(shortPeriod(lastYear.first()));
        }
    }
    if (!table)
        return;

    info.revenue = table->sum(kRevenue, keys);
    info.operatingProfit = table->sum(QStringLiteral("영업이익"), keys);
    info.netProfit = table->sum(QStringLiteral("지배주주순이익"), keys);
    info.netIsControlling = info.netProfit.has_value();
    if (!info.netProfit)
        info.netProfit = table->sum(kNet, keys);
}

void FinanceService::parseIntegration(const QByteArray &json, FinanceInfo &info)
{
    const QJsonObject root = QJsonDocument::fromJson(json).object();
    const QString type = root.value(QLatin1String("stockEndType")).toString();
    info.isFund = !type.isEmpty() && type != QLatin1String("stock");
    if (info.isFund) {
        info.dividendYield = number(root.value(QLatin1String("etfKeyIndicator")).toObject()
                                        .value(QLatin1String("dividendYieldTtm")));
        return;
    }
    for (const QJsonValue &v : root.value(QLatin1String("totalInfos")).toArray()) {
        const QJsonObject o = v.toObject();
        const QString code = o.value(QLatin1String("code")).toString();
        if (code == QLatin1String("dividend"))
            info.dividendPerShare = number(o.value(QLatin1String("value")));
        else if (code == QLatin1String("dividendYieldRatio"))
            info.dividendYield = number(o.value(QLatin1String("value")));
    }
}

// ── DART 재무상태표 ──

DartState FinanceService::dartStateOf(const QString &status)
{
    if (status == QLatin1String("000"))
        return DartState::Ok;
    if (status == QLatin1String("013") || status == QLatin1String("014"))
        return DartState::NoData;
    if (status == QLatin1String("010") || status == QLatin1String("011") || status == QLatin1String("012")
        || status == QLatin1String("901"))
        return DartState::KeyError;
    if (status == QLatin1String("020"))
        return DartState::LimitExceeded;
    return DartState::Failed;
}

DartState FinanceService::parseBalance(const QByteArray &json, const QString &period, FinanceInfo &info)
{
    const QJsonObject root = QJsonDocument::fromJson(json).object();
    const DartState state = dartStateOf(root.value(QLatin1String("status")).toString());
    if (state != DartState::Ok)
        return state;

    std::optional<double> assets, equity, controlling, minority;
    QString currency;
    const QDate periodEnd = QDate(period.left(4).toInt(), period.mid(4, 2).toInt(), 1).addMonths(1).addDays(-1);
    for (const QJsonValue &v : root.value(QLatin1String("list")).toArray()) {
        const QJsonObject o = v.toObject();
        if (o.value(QLatin1String("sj_div")).toString() != QLatin1String("BS"))
            continue;
        // 접수번호 앞 8자리는 접수일. 결산일보다 먼저 접수됐으면 다른 해의 보고서다
        const QDate filed = QDate::fromString(o.value(QLatin1String("rcept_no")).toString().left(8),
                                              QStringLiteral("yyyyMMdd"));
        if (filed.isValid() && filed <= periodEnd)
            return DartState::NoData;

        const auto amount = number(o.value(QLatin1String("thstrm_amount")));
        if (!amount)
            continue;
        const QString id = o.value(QLatin1String("account_id")).toString();
        QString name = o.value(QLatin1String("account_nm")).toString();
        name.remove(QLatin1Char(' '));
        // 표준 계정 ID가 우선, 없으면 계정 이름으로 찾는다
        auto take = [&](std::optional<double> &target, const char *accountId, bool nameMatches) {
            if (id == QLatin1String(accountId) || (!target && nameMatches))
                target = amount;
        };
        take(assets, "ifrs-full_Assets", name == QStringLiteral("자산총계"));
        take(equity, "ifrs-full_Equity", name == QStringLiteral("자본총계"));
        const bool isMinority = name.contains(QStringLiteral("비지배"));
        take(minority, "ifrs-full_NoncontrollingInterests", isMinority);
        take(controlling, "ifrs-full_EquityAttributableToOwnersOfParent",
             !isMinority && name.contains(QStringLiteral("지배기업")));
        if (currency.isEmpty())
            currency = o.value(QLatin1String("currency")).toString();
    }
    if (!assets && !equity)
        return DartState::NoData;

    if (!controlling && equity) {
        if (minority)
            controlling = *equity - *minority;
        else if (!info.consolidated)
            controlling = equity; // 개별 재무제표에는 비지배지분이 없다
    }
    info.assets = assets;
    info.equity = equity;
    info.controllingEquity = controlling;
    info.balanceDate = shortPeriod(period);
    if (!currency.isEmpty())
        info.currency = currency;
    return DartState::Ok;
}

// ── DART 고유번호 (종목코드 → 회사 번호). 받은 목록은 캐시 폴더에 보관 ──

QString FinanceService::corpCodeOf(const QString &stockCode) const
{
    const auto it = m_corpCodes.constFind(stockCode);
    if (it != m_corpCodes.constEnd())
        return *it;
    // 우선주(005935)는 보통주(005930)와 같은 회사
    return m_corpCodes.value(stockCode.left(5) + QLatin1Char('0'));
}

QString FinanceService::corpCachePath()
{
    return QDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation))
        .filePath(QStringLiteral("dart_corp_codes.txt"));
}

void FinanceService::loadCorpCache()
{
    if (m_corpCacheRead)
        return;
    m_corpCacheRead = true;
    QFile f(corpCachePath());
    if (!f.open(QIODevice::ReadOnly))
        return;
    m_corpLoadedAt = QFileInfo(f).lastModified().toMSecsSinceEpoch();
    while (!f.atEnd()) {
        const QList<QByteArray> parts = f.readLine().trimmed().split(' ');
        if (parts.size() == 2)
            m_corpCodes.insert(QString::fromLatin1(parts[0]), QString::fromLatin1(parts[1]));
    }
    if (m_corpCodes.size() < kMinCorpCodes)
        m_corpLoadedAt = 0;
}

void FinanceService::downloadCorpCodes()
{
    m_corpDownloading = true;
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("crtfc_key"), QString::fromLatin1(QUrl::toPercentEncoding(m_dartKey)));
    QNetworkReply *reply = get(QString::fromLatin1(kDartUrl) + QStringLiteral("corpCode.xml?")
                                   + q.toString(QUrl::FullyEncoded), true);
    connect(reply, &QNetworkReply::finished, this, [this, reply, revision = m_keyRevision] {
        reply->deleteLater();
        if (revision != m_keyRevision)
            return;
        const QByteArray data = reply->error() == QNetworkReply::NoError ? reply->readAll() : QByteArray();
        if (!data.startsWith("PK")) {
            // 오류는 ZIP 대신 <result><status>010</status>... 로 온다
            QXmlStreamReader xml(data);
            QString status;
            while (!xml.atEnd() && status.isEmpty()) {
                if (xml.readNext() == QXmlStreamReader::StartElement && xml.name() == QLatin1String("status"))
                    status = xml.readElementText();
            }
            const DartState state = dartStateOf(status);
            corpCodesReady(state == DartState::Ok ? DartState::Failed : state);
            return;
        }
        // 풀면 수십 MB라서 화면이 멈추지 않게 다른 스레드에서 읽는다
        auto codes = std::make_shared<QHash<QString, QString>>();
        QThread *thread = QThread::create([data, codes] { *codes = parseCorpCodes(data); });
        connect(thread, &QThread::finished, this, [this, codes, revision] {
            if (revision != m_keyRevision)
                return;
            if (codes->isEmpty()) {
                corpCodesReady(DartState::Failed);
                return;
            }
            m_corpCodes = *codes;
            if (m_corpCodes.size() < kMinCorpCodes) {
                corpCodesReady(DartState::Ok); // 이번에만 쓰고 보관하지 않는다
                return;
            }
            m_corpLoadedAt = QDateTime::currentMSecsSinceEpoch();
            QDir().mkpath(QFileInfo(corpCachePath()).absolutePath());
            QSaveFile f(corpCachePath());
            if (f.open(QIODevice::WriteOnly)) {
                for (auto it = m_corpCodes.constBegin(); it != m_corpCodes.constEnd(); ++it)
                    f.write(it.key().toLatin1() + ' ' + it.value().toLatin1() + '\n');
                f.commit();
            }
            corpCodesReady(DartState::Ok);
        });
        connect(thread, &QThread::finished, thread, &QObject::deleteLater);
        thread->start();
    });
}

void FinanceService::corpCodesReady(DartState state)
{
    m_corpDownloading = false;
    const QVector<JobPtr> waiters = std::exchange(m_corpWaiters, {});
    for (const JobPtr &job : waiters) {
        if (!isCurrent(job))
            continue;
        if (state != DartState::Ok)
            finish(job, state);
        else if (corpCodeOf(job->info.code).isEmpty())
            finish(job, DartState::NoData);
        else
            requestBalance(job, 0);
    }
}

QHash<QString, QString> FinanceService::parseCorpCodes(const QByteArray &zip)
{
    QHash<QString, QString> codes;
    QBuffer buffer;
    buffer.setData(zip);
    if (!buffer.open(QIODevice::ReadOnly))
        return codes;
    QZipReader reader(&buffer);
    QByteArray data;
    for (const QZipReader::FileInfo &f : reader.fileInfoList()) {
        if (f.isFile && f.filePath.endsWith(QLatin1String(".xml"), Qt::CaseInsensitive) && f.size < kMaxCorpXmlBytes) {
            data = reader.fileData(f.filePath);
            break;
        }
    }

    QHash<QString, QString> modified; // 같은 종목코드가 여러 번 나오면 최근에 바뀐 회사
    QXmlStreamReader xml(data);
    QString corp, stock, date;
    while (!xml.atEnd()) {
        const auto token = xml.readNext();
        if (token == QXmlStreamReader::StartElement) {
            if (xml.name() == QLatin1String("list")) {
                corp.clear();
                stock.clear();
                date.clear();
            } else if (xml.name() == QLatin1String("corp_code")) {
                corp = xml.readElementText().trimmed();
            } else if (xml.name() == QLatin1String("stock_code")) {
                stock = xml.readElementText().trimmed(); // 비상장사는 빈 칸
            } else if (xml.name() == QLatin1String("modify_date")) {
                date = xml.readElementText().trimmed();
            }
        } else if (token == QXmlStreamReader::EndElement && xml.name() == QLatin1String("list")) {
            if (stock.size() == 6 && corp.size() == 8 && date >= modified.value(stock)) {
                codes.insert(stock, corp);
                modified.insert(stock, date);
            }
        }
    }
    return codes;
}

// ── 표시 문자열 ──

FinanceText FinanceService::describe(const FinanceInfo &info, double marketCap)
{
    FinanceText t;
    t.netLabel = info.netIsControlling ? QStringLiteral("순이익(지배)") : QStringLiteral("당기순이익");
    t.dividendLabel = info.isFund ? QStringLiteral("분배율") : QStringLiteral("배당");
    if (info.loading) {
        t.revenue = t.operatingProfit = t.netProfit = t.assets = t.dividend = t.controllingRevenue = t.revenueToCap
            = QStringLiteral("…");
        t.note = QStringLiteral("재무 정보 불러오는 중…");
        return t;
    }

    t.revenue = wonText(info.revenue);
    t.operatingProfit = wonText(info.operatingProfit);
    t.netProfit = wonText(info.netProfit);

    const QString yield = info.dividendYield ? QString::number(*info.dividendYield, 'f', 2) + QLatin1Char('%') : QString();
    if (info.dividendPerShare)
        t.dividend = QStringLiteral("%1원").arg(krLocale().toString(*info.dividendPerShare, 'f', 0))
                   + (yield.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(yield));
    else
        t.dividend = yield.isEmpty() ? QStringLiteral("-") : yield;

    // 우선주의 시가총액으로는 회사 전체 매출과 비교할 수 없다 (보통주 코드는 0으로 끝난다)
    const bool preferred = !info.isFund && !info.code.endsWith(QLatin1Char('0'));
    const auto controlling = info.controllingRevenue();
    if (info.dart == DartState::Loading) {
        t.assets = t.controllingRevenue = t.revenueToCap = QStringLiteral("…");
    } else {
        t.assets = wonText(info.assets, info.currency);
        t.controllingRevenue = wonText(controlling);
        t.revenueToCap = controlling && marketCap > 0 && !preferred
            ? QStringLiteral("%1배").arg(krLocale().toString(*controlling / marketCap, 'f', 2))
            : QStringLiteral("-");
    }

    if (info.isFund) {
        t.note = QStringLiteral("ETF·ETN은 재무제표가 없습니다 · 분배율은 최근 1년 기준");
        return t;
    }
    QStringList notes;
    if (info.failed)
        notes << QStringLiteral("재무 정보를 일부 불러오지 못했습니다");
    if (!info.incomePeriod.isEmpty())
        notes << QStringLiteral("매출·이익: %1").arg(info.incomePeriod);
    switch (info.dart) {
    case DartState::Ok: {
        notes << QStringLiteral("자산: %1 말 %2").arg(info.balanceDate, info.consolidated ? QStringLiteral("연결")
                                                                                       : QStringLiteral("개별"));
        if (const auto ratio = info.controllingRatio(); ratio && controlling)
            notes << QStringLiteral("지배주주매출(추정) = 매출 × 지배주주지분 비율 %1%")
                         .arg(QString::number(*ratio * 100, 'f', 1));
        if (preferred)
            notes << QStringLiteral("우선주는 시총 대비 비율을 계산하지 않습니다");
        break;
    }
    case DartState::NoKey:
        notes << QStringLiteral("자산·지배주주매출은 설정에 DART 인증키를 넣으면 표시됩니다");
        break;
    case DartState::Loading:
        notes << QStringLiteral("자산 불러오는 중…");
        break;
    case DartState::NoData:
        notes << QStringLiteral("DART에 재무상태표가 없습니다");
        break;
    case DartState::KeyError:
        notes << QStringLiteral("DART 인증키를 확인해 주세요 (등록되지 않았거나 사용할 수 없는 키)");
        break;
    case DartState::LimitExceeded:
        notes << QStringLiteral("DART 하루 조회 한도를 넘었습니다");
        break;
    case DartState::Failed:
        notes << QStringLiteral("DART에서 자산을 불러오지 못했습니다");
        break;
    }
    t.note = notes.join(QStringLiteral(" · "));
    return t;
}
