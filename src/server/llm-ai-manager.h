#ifndef _LLM_AI_MANAGER_H
#define _LLM_AI_MANAGER_H

#include <QObject>
#include <QMap>
#include <QSet>
#include <QStringList>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QPointer>

class Room;
class ServerPlayer;
struct LogMessage;

struct LLMPlayerImpression {
    LLMPlayerImpression() : confidence(0), trust(0) {}

    QString roleGuess;
    int confidence;
    int trust;
    QString note;
};

class LLMAIManager : public QObject {
    Q_OBJECT

public:
    static LLMAIManager *getInstance();

    void assignPersonas(Room *room);
    void recordLog(Room *room, const LogMessage &log);
    void recordChat(Room *room, ServerPlayer *player, const QString &text);
    void prepareTurn(QObject *player);

public slots:
    void triggerLLM(QObject *player);
    void triggerTacticalLLM(QObject *player);

private slots:
    void onLLMResponse(QNetworkReply *reply);

private:
    LLMAIManager();
    ~LLMAIManager();

    static LLMAIManager *m_instance;

    QNetworkAccessManager *m_networkManager;
    QMap<Room *, QStringList> m_roomLogs;
    QMap<Room *, QStringList> m_roomRecentSpeech; // recent spoken chat texts in the room
    QMap<QString, QString> m_playerPersonas; // player name -> persona archetype
    mutable QMap<QString, QStringList> m_playerRecentSpeech; // player name -> recent messages
    QSet<QString> m_pendingPlayers; // player names with active requests in-flight
    QSet<QString> m_scheduledPlayers; // player names waiting for a reaction timer
    QMap<QString, qint64> m_playerLastSpeakTime; // player name -> last speak timestamp (ms since epoch)
    QMap<QString, QString> m_playerTriggerContext; // player name -> event that caused the request
    QMap<QString, qint64> m_playerLastTacticalRequest;
    QMap<Room *, int> m_roomChatChainDepth;
    QMap<Room *, qint64> m_roomLastChatTime;
    QMap<Room *, QString> m_roomLastChatSpeaker;
    QMap<Room *, QMap<QString, QMap<QString, LLMPlayerImpression> > > m_roomImpressions;
    QMap<QNetworkReply *, QPointer<Room> > m_replyRooms;

    QString translateLog(const LogMessage &log) const;
    QString getSystemPrompt(ServerPlayer *player, const QString &requestKind) const;
    void sendRequest(QObject *player, const QString &requestKind);
    bool hasPendingRequest(const QString &playerName, const QString &requestKind) const;
    void scheduleReaction(ServerPlayer *player, const QString &event, int delayMs);
    void triggerLivingReaction(Room *room, const LogMessage &log, const QString &event);
    void triggerDeadSpectator(Room *room);
};

#endif // _LLM_AI_MANAGER_H
