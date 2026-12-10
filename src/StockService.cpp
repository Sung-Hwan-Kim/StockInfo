#include "StockService.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QUrl>
#include <QUrlQuery>

namespace {

const char kIndexUrl[] = "https://polling.finance.naver.com/api/realtime/domestic/index/";
const char kStockUrl[] = "https://polling.finance.naver.com/api/realtime/domestic/stock/";
const char kSearchUrl[] = "https://ac.stock.naver.com/ac";
const char kChartUrl[] = "https://fchart.stock.naver.com/sise.nhn";

constexpr int kCodesPerRequest = 30;
constexpr int kTimeoutMs = 10000;

QString str(const QJsonObject &o, const char *key)
{
    const QJsonValue v = o.value(QLatin1String(key));
    if (v.isString())
        return v.toString();
    if (v.isDouble())
        return QString::number(v.toDouble());
    return {};
}

double num(const QJsonObject &o, const char *rawKey, const char *fmtKey)
{
    QString s = str(o, rawKey);
    if (s.isEmpty())
        s = str(o, fmtKey);
    s.remove(QLatin1Char(','));
    bool ok = false;
    const double v = s.toDouble(&ok);
    return ok ? v : 0.0;
}

int sign(double v)
{
    if (v > 1e-9)
        return 1;
    if (v < -1e-9)
        return -1;
    return 0;
}

QString stripSign(QString s)
{
    s = s.trimmed();
    if (s.startsWith(QLatin1Char('-')) || s.startsWith(QLatin1Char('+')))
        s.remove(0, 1);
    return s;
}

QDateTime parseTime(const QString &s)
{
    QDateTime t = QDateTime::fromString(s, Qt::ISODateWithMs);
    if (!t.isValid())
        t = QDateTime::fromString(s, Qt::ISODate);
    return t;
}

// 거래소 한 곳의 시세 읽기.
// KRX는 종목 객체 그대로, NXT는 그 안의 overMarketPriceInfo 객체 (현재가 키가 overPrice)
VenuePrice parseVenue(const QJsonObject &o, bool isNxt)
{
    VenuePrice v;
    const char *priceKey = isNxt ? "overPrice" : "closePrice";
    v.price = str(o, priceKey);
    v.priceValue = num(o, isNxt ? "overPriceRaw" : "closePriceRaw", priceKey);
    // NXT는 체결이 없으면 "0" 또는 빈 값이 올 수 있다
    v.valid = isNxt ? v.priceValue > 0 : !v.price.isEmpty();
    if (!v.valid)
        return v;

    v.change = stripSign(str(o, "compareToPreviousClosePrice"));
    v.changeValue = qAbs(num(o, "compareToPreviousClosePriceRaw", "compareToPreviousClosePrice"));

    // 등락 구분 코드: 1 상한, 2 상승, 3 보합, 4 하한, 5 하락
    const QString dirCode = o.value(QLatin1String("compareToPreviousPrice")).toObject()
                                .value(QLatin1String("code")).toString();
    if (dirCode == QLatin1String("1") || dirCode == QLatin1String("2"))
        v.direction = 1;
    else if (dirCode == QLatin1String("4") || dirCode == QLatin1String("5"))
        v.direction = -1;
    v.limit = (dirCode == QLatin1String("1") || dirCode == QLatin1String("4"));

    QString rateStr = str(o, "fluctuationsRatioRaw");
    if (rateStr.isEmpty())
        rateStr = str(o, "fluctuationsRatio");
    v.rate = v.direction * qAbs(stripSign(rateStr).remove(QLatin1Char(',')).toDouble());

    v.open = str(o, "openPrice");
    v.high = str(o, "highPrice");
    v.low = str(o, "lowPrice");
    v.openValue = num(o, "openPriceRaw", "openPrice");
    v.highValue = num(o, "highPriceRaw", "highPrice");
    v.lowValue = num(o, "lowPriceRaw", "lowPrice");
    v.volume = str(o, "accumulatedTradingVolume");
    v.tradeValue = str(o, "accumulatedTradingValue");
    v.volumeValue = num(o, "accumulatedTradingVolumeRaw", "accumulatedTradingVolume");
    v.status = str(o, isNxt ? "overMarketStatus" : "marketStatus");
    v.session = str(o, isNxt ? "tradingSessionType" : "marketSessionType");
    if (!isNxt)
        v.detail = str(o, "marketStatusDetailType");
    v.tradedAt = parseTime(str(o, "localTradedAt"));
    return v;
}

// 위에 보여줄 거래소로 NXT를 쓸지
bool useNxtPrice(const Quote &q, PriceSource source)
{
    if (!q.nxt.valid)
        return false;
    switch (source) {
    case PriceSource::Krx:
        return false;
    case PriceSource::Nxt:
        return true;
    case PriceSource::Integrated:
        break;
    }
    if (!q.krx.valid)
        return true;
    // NXT 프리마켓·애프터마켓(장 마감 뒤 다음 날 아침까지 포함)에는 NXT, 메인마켓 시간에는 KRX.
    // KRX는 15:30 정규장이 끝난 뒤에도 시간외 거래 때문에 marketStatus가 OPEN으로 오므로
    // KRX 상태 대신 NXT 세션으로 나눈다.
    if (q.nxt.session == QLatin1String("PRE_MARKET") || q.nxt.session == QLatin1String("AFTER_MARKET"))
        return true;
    if (q.nxt.session == QLatin1String("REGULAR_MARKET"))
        return false;
    // 세션 정보가 없으면: KRX 장중이면 KRX, 아니면 더 최근에 체결된 쪽
    if (q.krx.status == QLatin1String("OPEN"))
        return false;
    return q.nxt.tradedAt.isValid() && q.krx.tradedAt.isValid() && q.nxt.tradedAt > q.krx.tradedAt;
}

} // namespace

StockService::StockService(QObject *parent)
    : QObject(parent)
    , m_nam(new QNetworkAccessManager(this))
{
}

QNetworkReply *StockService::get(const QString &url)
{
    QNetworkRequest req{QUrl(url)};
    req.setHeader(QNetworkRequest::UserAgentHeader,
                  QStringLiteral("Mozilla/5.0 (StockInfo Qt viewer)"));
    req.setRawHeader("Accept", "application/json");
    req.setTransferTimeout(kTimeoutMs);
    req.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    return m_nam->get(req);
}

void StockService::fetchIndexes()
{
    ++m_pendingQuotes;
    QNetworkReply *reply = get(QString::fromLatin1(kIndexUrl) + QStringLiteral("KOSPI,KOSDAQ"));
    connect(reply, &QNetworkReply::finished, this, [this, reply] { handleQuoteReply(reply, true); });
}

void StockService::fetchStocks(const QStringList &codes)
{
    for (int i = 0; i < codes.size(); i += kCodesPerRequest) {
        const QStringList chunk = codes.mid(i, kCodesPerRequest);
        ++m_pendingQuotes;
        QNetworkReply *reply = get(QString::fromLatin1(kStockUrl) + chunk.join(QLatin1Char(',')));
        connect(reply, &QNetworkReply::finished, this, [this, reply] { handleQuoteReply(reply, false); });
    }
}

void StockService::handleQuoteReply(QNetworkReply *reply, bool isIndex)
{
    reply->deleteLater();
    --m_pendingQuotes;

    if (reply->error() != QNetworkReply::NoError) {
        emit quoteFailed(isIndex ? tr("지수 조회 실패: %1").arg(reply->errorString())
                                 : tr("종목 조회 실패: %1").arg(reply->errorString()),
                         isIndex);
    } else {
        const QList<Quote> quotes = parseQuotes(reply->readAll(), m_priceSource);
        if (isIndex)
            emit indexesUpdated(quotes);
        else
            emit stocksUpdated(quotes);
    }

    if (m_pendingQuotes == 0)
        emit allQuotesFinished();
}

QList<Quote> StockService::parseQuotes(const QByteArray &json, PriceSource source)
{
    QList<Quote> out;
    const QJsonDocument doc = QJsonDocument::fromJson(json);
    const QJsonArray datas = doc.object().value(QLatin1String("datas")).toArray();
    for (const QJsonValue &v : datas) {
        const QJsonObject o = v.toObject();
        Quote q;
        q.code = str(o, "itemCode");
        q.name = str(o, "stockName");
        q.exchange = o.value(QLatin1String("stockExchangeType")).toObject().value(QLatin1String("code")).toString();
        q.marketStatus = str(o, "marketStatus");
        q.marketCap = num(o, "marketValueFullRaw", "marketValueFull");

        // 거래소별 시세 (NXT에서 거래되는 종목만 overMarketPriceInfo가 온다)
        q.krx = parseVenue(o, false);
        const QJsonObject over = o.value(QLatin1String("overMarketPriceInfo")).toObject();
        if (!over.isEmpty())
            q.nxt = parseVenue(over, true);

        // 현재가/대비/등락률/체결 시각: 기준 거래소
        const bool nxt = useNxtPrice(q, source);
        const VenuePrice &p = nxt ? q.nxt : q.krx;
        q.source = nxt ? QStringLiteral("NXT") : QStringLiteral("KRX");
        q.price = p.price;
        q.change = p.change;
        q.rate = p.rate;
        q.direction = p.direction;
        q.limit = p.limit;
        q.priceValue = p.priceValue;
        q.tradedAt = p.tradedAt;

        // 시가/고가/저가/거래량/거래대금: 통합이면 KRX+NXT 합산 값, 아니면 기준 거래소 값
        const QJsonObject integ = o.value(QLatin1String("integratedPriceInfo")).toObject();
        if (source == PriceSource::Integrated && !integ.isEmpty()) {
            q.integrated = true;
            q.open = str(integ, "openPrice");
            q.high = str(integ, "highPrice");
            q.low = str(integ, "lowPrice");
            q.volume = str(integ, "accumulatedTradingVolume");
            q.tradeValue = str(integ, "accumulatedTradingValue");
            q.openValue = num(integ, "openPriceRaw", "openPrice");
            q.highValue = num(integ, "highPriceRaw", "highPrice");
            q.lowValue = num(integ, "lowPriceRaw", "lowPrice");
            q.volumeValue = num(integ, "accumulatedTradingVolumeRaw", "accumulatedTradingVolume");
        } else {
            q.open = p.open;
            q.high = p.high;
            q.low = p.low;
            q.volume = p.volume;
            q.tradeValue = p.tradeValue;
            q.openValue = p.openValue;
            q.highValue = p.highValue;
            q.lowValue = p.lowValue;
            q.volumeValue = p.volumeValue;
        }

        // 전일 종가 대비 고가/저가 등락률
        q.prevClose = p.priceValue - p.direction * p.changeValue;
        q.hasHighLow = q.prevClose > 0 && q.highValue > 0 && q.lowValue > 0;
        if (q.hasHighLow) {
            q.highRate = (q.highValue - q.prevClose) / q.prevClose * 100.0;
            q.lowRate = (q.lowValue - q.prevClose) / q.prevClose * 100.0;
            q.highDirection = sign(q.highValue - q.prevClose);
            q.lowDirection = sign(q.lowValue - q.prevClose);
        }

        if (!q.code.isEmpty())
            out.append(q);
    }
    return out;
}

void StockService::search(const QString &query)
{
    const QString q = query.trimmed();
    if (q.isEmpty()) {
        emit searchFinished(query, {});
        return;
    }

    QUrl url(QString::fromLatin1(kSearchUrl));
    QUrlQuery uq;
    uq.addQueryItem(QStringLiteral("q"), q);
    uq.addQueryItem(QStringLiteral("target"), QStringLiteral("stock"));
    url.setQuery(uq);

    QNetworkReply *reply = get(url.toString(QUrl::FullyEncoded));
    connect(reply, &QNetworkReply::finished, this, [this, reply, query] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit searchFailed(query, tr("종목 검색 실패: %1").arg(reply->errorString()));
            emit searchFinished(query, {});
            return;
        }
        QList<SearchItem> items;
        const QJsonArray arr = QJsonDocument::fromJson(reply->readAll()).object()
                                   .value(QLatin1String("items")).toArray();
        for (const QJsonValue &v : arr) {
            const QJsonObject o = v.toObject();
            if (o.value(QLatin1String("nationCode")).toString() != QLatin1String("KOR"))
                continue;
            SearchItem it;
            it.code = o.value(QLatin1String("code")).toString();
            it.name = o.value(QLatin1String("name")).toString();
            it.market = o.value(QLatin1String("typeCode")).toString().toUpper();
            if (!it.code.isEmpty())
                items.append(it);
        }
        emit searchFinished(query, items);
    });
}

void StockService::fetchChart(const QString &symbol, const QString &timeframe, int count)
{
    QUrl url(QString::fromLatin1(kChartUrl));
    QUrlQuery uq;
    uq.addQueryItem(QStringLiteral("symbol"), symbol);
    uq.addQueryItem(QStringLiteral("timeframe"), timeframe);
    uq.addQueryItem(QStringLiteral("count"), QString::number(count));
    uq.addQueryItem(QStringLiteral("requestType"), QStringLiteral("0"));
    url.setQuery(uq);

    QNetworkReply *reply = get(url.toString(QUrl::FullyEncoded));
    connect(reply, &QNetworkReply::finished, this, [this, reply, symbol, timeframe] {
        reply->deleteLater();
        if (reply->error() != QNetworkReply::NoError) {
            emit chartFailed(symbol, timeframe, tr("차트 조회 실패: %1").arg(reply->errorString()));
            return;
        }
        // 응답은 EUC-KR XML이지만 필요한 값(날짜|시가|고가|저가|종가|거래량)은 모두 ASCII
        const QString body = QString::fromLatin1(reply->readAll());
        int decimals = 0;
        static const QRegularExpression precisionRe(QStringLiteral("precision=\"(\\d+)\""));
        const QRegularExpressionMatch pm = precisionRe.match(body);
        if (pm.hasMatch())
            decimals = pm.captured(1).toInt();

        QVector<Candle> candles;
        static const QRegularExpression itemRe(QStringLiteral("data=\"([^\"]+)\""));
        auto it = itemRe.globalMatch(body);
        while (it.hasNext()) {
            const QStringList f = it.next().captured(1).split(QLatin1Char('|'));
            if (f.size() < 6)
                continue;
            Candle c;
            c.date = QDate::fromString(f[0], QStringLiteral("yyyyMMdd"));
            c.open = f[1].toDouble();
            c.high = f[2].toDouble();
            c.low = f[3].toDouble();
            c.close = f[4].toDouble();
            c.volume = f[5].toDouble();
            if (c.date.isValid() && c.close > 0) {
                // 거래가 없던 날(시/고/저가 0)은 종가로 채움
                if (c.open <= 0) c.open = c.close;
                if (c.high <= 0) c.high = qMax(c.open, c.close);
                if (c.low <= 0) c.low = qMin(c.open, c.close);
                candles.append(c);
            }
        }
        if (candles.isEmpty())
            emit chartFailed(symbol, timeframe, tr("차트 데이터가 없습니다."));
        else
            emit chartLoaded(symbol, timeframe, candles, decimals);
    });
}

QString StockService::marketStatusText(const QString &status)
{
    if (status == QLatin1String("OPEN"))
        return tr("장중");
    if (status == QLatin1String("CLOSE"))
        return tr("장마감");
    if (status == QLatin1String("PREOPEN") || status == QLatin1String("PRE_OPEN"))
        return tr("장전");
    if (status.isEmpty())
        return {};
    return status;
}

QString StockService::venueStatusText(const VenuePrice &v, bool isNxt)
{
    if (!isNxt) {
        // KRX는 정규장(09:00~15:30)이 끝나도 시간외 거래 때문에 OPEN으로 온다
        if (v.status == QLatin1String("OPEN")) {
            if (v.session == QLatin1String("afterMarket"))
                return tr("시간외 단일가");
            if (v.session == QLatin1String("preMarket"))
                return tr("장전 시간외");
            if (v.detail == QLatin1String("break")) {
                const int hourKst = QDateTime::currentDateTimeUtc().addSecs(9 * 3600).time().hour();
                return hourKst < 12 ? tr("장전") : tr("장마감");
            }
        }
        return marketStatusText(v.status);
    }

    QString session;
    if (v.session == QLatin1String("PRE_MARKET"))
        session = tr("프리마켓");
    else if (v.session == QLatin1String("REGULAR_MARKET"))
        session = tr("메인마켓");
    else if (v.session == QLatin1String("AFTER_MARKET"))
        session = tr("애프터마켓");

    if (v.status == QLatin1String("OPEN"))
        return session.isEmpty() ? tr("장중") : session;
    if (v.status == QLatin1String("CLOSE"))
        return session.isEmpty() ? tr("장마감") : session + tr(" 마감");
    if (v.status == QLatin1String("PREOPEN") || v.status == QLatin1String("PRE_OPEN"))
        return session.isEmpty() ? tr("장전") : session + tr(" 전");
    if (session.isEmpty())
        return v.status;
    return v.status.isEmpty() ? session : session + QLatin1Char(' ') + v.status;
}

QString StockService::statusText(const Quote &q)
{
    if (q.source == QLatin1String("NXT"))
        return QStringLiteral("NXT ") + venueStatusText(q.nxt, true);
    if (q.krx.valid)
        return venueStatusText(q.krx, false);
    return marketStatusText(q.marketStatus);
}

PriceSource StockService::priceSourceFromString(const QString &s)
{
    if (s.compare(QLatin1String("KRX"), Qt::CaseInsensitive) == 0)
        return PriceSource::Krx;
    if (s.compare(QLatin1String("NXT"), Qt::CaseInsensitive) == 0)
        return PriceSource::Nxt;
    return PriceSource::Integrated;
}

QString StockService::priceSourceToString(PriceSource source)
{
    switch (source) {
    case PriceSource::Krx: return QStringLiteral("KRX");
    case PriceSource::Nxt: return QStringLiteral("NXT");
    case PriceSource::Integrated: break;
    }
    return QStringLiteral("Integrated");
}

QString StockService::priceSourceDisplayName(PriceSource source)
{
    switch (source) {
    case PriceSource::Krx: return tr("KRX (한국거래소)");
    case PriceSource::Nxt: return tr("NXT (넥스트레이드)");
    case PriceSource::Integrated: break;
    }
    return tr("통합 (KRX + NXT)");
}
