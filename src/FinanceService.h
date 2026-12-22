#pragma once

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>
#include <optional>

class QNetworkAccessManager;
class QNetworkReply;

// DART(전자공시) 재무상태표 조회 상태
enum class DartState { NoKey, Loading, Ok, NoData, KeyError, LimitExceeded, Failed };

// 종목 한 개의 재무 정보. 금액은 원 단위, 값이 없으면 nullopt
struct FinanceInfo
{
    QString code;
    bool loading = true;  // 매출/이익/배당 조회 중
    bool failed = false;  // 매출/이익/배당 조회 실패
    bool isFund = false;  // ETF 등 재무제표가 없는 종목

    // 매출/이익 (네이버 금융): 최근 4분기 합계, 분기 자료가 모자라면 최근 연간
    std::optional<double> revenue;
    std::optional<double> operatingProfit;
    std::optional<double> netProfit;
    bool netIsControlling = true; // false: 지배주주순이익이 없어 당기순이익으로 대신함
    QString incomePeriod;         // "최근 4분기 합계(~26.09)" / "25.12 연간"

    // 배당 (네이버 금융)
    std::optional<double> dividendPerShare; // 원
    std::optional<double> dividendYield;    // %

    // 재무상태표 (DART)
    DartState dart = DartState::NoKey;
    std::optional<double> assets;            // 자산총계
    std::optional<double> equity;            // 자본총계
    std::optional<double> controllingEquity; // 지배기업 소유주지분
    QString currency = QStringLiteral("KRW");
    QString balanceDate;                     // "26.09"
    bool consolidated = true;                // 연결 / 개별 재무제표

    // 자본총계 가운데 지배주주지분 비율 (0 ~ 1). 자본잠식이면 계산하지 않는다
    std::optional<double> controllingRatio() const;
    // 지배주주매출 = 매출 × 지배주주지분 비율 (공시되는 값이 아니라 추정값)
    std::optional<double> controllingRevenue() const;
};

// 화면에 그대로 쓰는 문자열 (PC/모바일 공용)
struct FinanceText
{
    QString revenue;
    QString operatingProfit;
    QString netLabel;
    QString netProfit;
    QString assets;
    QString dividendLabel;
    QString dividend;
    QString controllingRevenue;
    QString revenueToCap;
    QString note; // 기준 기간, 계산 방법, 인증키 안내
};

// 종목 상세의 재무 정보. 매출/이익/배당은 네이버 금융, 자산/자본은 금융감독원 OpenDART
class FinanceService : public QObject
{
    Q_OBJECT
public:
    explicit FinanceService(QObject *parent = nullptr);

    // OpenDART 인증키. 비어 있으면 자산과 지배주주매출은 조회하지 않는다
    void setDartKey(const QString &key);

    // 재무 정보 요청. 최근에 받은 값이 있으면 다시 받지 않는다. 결과는 updated()로 알린다
    void fetch(const QString &code);
    FinanceInfo info(const QString &code) const { return m_infos.value(code); }

    // marketCap: 현재 시가총액 (원)
    static FinanceText describe(const FinanceInfo &info, double marketCap);

    static const char kDartHomepage[];

signals:
    void updated(const QString &code);
    void dartKeyChanged();

private:
    // 응답 해석 (네트워크와 분리)
    static void parseIncome(const QByteArray &quarterJson, const QByteArray &annualJson, FinanceInfo &info,
                            QStringList &periods, int &fiscalMonth);
    static void parseIntegration(const QByteArray &json, FinanceInfo &info);
    static QHash<QString, QString> parseCorpCodes(const QByteArray &zip);
    static DartState parseBalance(const QByteArray &json, const QString &period, FinanceInfo &info);
    static DartState dartStateOf(const QString &status);

    // 조회할 보고서 한 건
    struct Report
    {
        QString period; // 결산월 "202609"
        int year = 0;   // 사업연도
        QString code;   // 11013 1분기 / 11012 반기 / 11014 3분기 / 11011 사업보고서
        bool consolidated = true;
    };
    struct Job
    {
        FinanceInfo info;
        int pending = 0;
        int failures = 0;
        QByteArray quarter, annual, integration;
        QVector<Report> reports;
    };
    using JobPtr = std::shared_ptr<Job>;
    static QVector<Report> reportsFor(const QStringList &periods, int fiscalMonth);

    QNetworkReply *get(const QString &url, bool dart);
    bool isCurrent(const JobPtr &job) const { return m_jobs.value(job->info.code) == job; }
    void publish(const JobPtr &job);
    void finish(const JobPtr &job, DartState state);
    void onNaverFinished(const JobPtr &job);
    void startDart(const JobPtr &job);
    void requestBalance(const JobPtr &job, int index);

    QString corpCodeOf(const QString &stockCode) const;
    static QString corpCachePath();
    void loadCorpCache();
    void downloadCorpCodes();
    void corpCodesReady(DartState state);

    QNetworkAccessManager *m_nam = nullptr;
    QString m_dartKey;
    int m_keyRevision = 0;

    QHash<QString, FinanceInfo> m_infos;
    QHash<QString, qint64> m_loadedAt; // 다 받은 시각 (ms)
    QHash<QString, JobPtr> m_jobs;     // 진행 중인 조회

    QHash<QString, QString> m_corpCodes; // 종목코드 → DART 고유번호
    qint64 m_corpLoadedAt = 0;           // 고유번호 목록을 받은 시각 (ms)
    bool m_corpCacheRead = false;
    bool m_corpDownloading = false;
    QVector<JobPtr> m_corpWaiters;
};
