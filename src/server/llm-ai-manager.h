#ifndef _LLM_AI_MANAGER_H
#define _LLM_AI_MANAGER_H

#include <QObject>
#include <QMap>
#include <QStringList>
#include <QNetworkAccessManager>
#include <QNetworkReply>

class Room;
class ServerPlayer;
struct LogMessage;

class LLMAIManager : public QObject {
    Q_OBJECT

public:
    static LLMAIManager *getInstance();

    void assignPersonas(Room *room);
    void recordLog(Room *room, const LogMessage &log);
    void recordChat(Room *room, ServerPlayer *player, const QString &text);

public slots:
    void triggerLLM(QObject *player);

private slots:
    void onLLMResponse(QNetworkReply *reply);

private:
    LLMAIManager();
    ~LLMAIManager();

    static LLMAIManager *m_instance;

    QNetworkAccessManager *m_networkManager;
    QMap<Room *, QStringList> m_roomLogs;
    QMap<QString, QString> m_playerPersonas; // player name -> persona archetype

    QString translateLog(const LogMessage &log) const;
    QString getSystemPrompt(ServerPlayer *player) const;
};

#endif // _LLM_AI_MANAGER_H
