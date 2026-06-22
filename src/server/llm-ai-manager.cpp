#include "llm-ai-manager.h"
#include "room.h"
#include "serverplayer.h"
#include "engine.h"
#include "roomthread.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QUrl>
#include <QNetworkRequest>
#include <QTime>
#include <QDebug>
#include <QFile>
#include <QTextStream>
#include <QDateTime>

static void writeLog(const QString &msg) {
    QFile file("/Users/tzheng/Developer/QSanguosha/llm_ai_debug.log");
    if (file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        QTextStream stream(&file);
        stream << QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss.zzz") << " - " << msg << "\n";
        file.close();
    }
}

LLMAIManager *LLMAIManager::m_instance = NULL;

LLMAIManager *LLMAIManager::getInstance() {
    if (m_instance == NULL) {
        m_instance = new LLMAIManager();
        writeLog("LLMAIManager singleton initialized.");
    }
    return m_instance;
}

LLMAIManager::LLMAIManager() {
    m_networkManager = new QNetworkAccessManager(this);
    connect(m_networkManager, SIGNAL(finished(QNetworkReply*)), this, SLOT(onLLMResponse(QNetworkReply*)));
}

LLMAIManager::~LLMAIManager() {
}

void LLMAIManager::assignPersonas(Room *room) {
    QStringList personas;
    personas << "舔狗" << "老阴逼" << "戏精" << "键盘侠";

    qsrand(QTime::currentTime().msec());
    foreach (ServerPlayer *p, room->getPlayers()) {
        if (p->getState() == "robot") {
            QString persona = personas.at(qrand() % personas.length());
            m_playerPersonas[p->objectName()] = persona;
            p->setProperty("llm_persona", persona);
            writeLog(QString("assignPersonas: Assigned persona %1 to bot %2").arg(persona).arg(p->objectName()));
        }
    }
}

void LLMAIManager::recordLog(Room *room, const LogMessage &log) {
    QString translated = translateLog(log);
    if (translated.isEmpty()) return;

    writeLog(QString("recordLog: %1").arg(translated));

    QStringList &logs = m_roomLogs[room];
    logs.append(translated);
    while (logs.size() > 30) {
        logs.removeFirst();
    }
}

QString LLMAIManager::translateLog(const LogMessage &log) const {
    if (log.type.isEmpty()) return "";

    QString fromName = log.from ? log.from->getGeneralName() : "";
    QString fromRole = log.from ? log.from->getRole() : "";
    QString fromStr = fromName.isEmpty() ? "" : QString("%1(%2, ID: %3)")
        .arg(Sanguosha->translate(fromName))
        .arg(Sanguosha->translate(fromRole))
        .arg(log.from->objectName());

    QStringList toStrList;
    foreach (ServerPlayer *p, log.to) {
        if (p) {
            toStrList << QString("%1(%2, ID: %3)")
                .arg(Sanguosha->translate(p->getGeneralName()))
                .arg(Sanguosha->translate(p->getRole()))
                .arg(p->objectName());
        }
    }
    QString toStr = toStrList.join(", ");

    QString cardName = log.card_str;
    bool ok;
    int cardId = log.card_str.toInt(&ok);
    if (ok) {
        const Card *card = Sanguosha->getCard(cardId);
        if (card) {
            cardName = card->getLogName();
        }
    } else if (!log.card_str.isEmpty()) {
        cardName = Sanguosha->translate(log.card_str);
    }

    if (log.type == "#UseCard") {
        return QString("%1 使用了 %2，目标是 %3").arg(fromStr).arg(cardName).arg(toStr);
    } else if (log.type == "#Damage") {
        return QString("%1 受到来自 %2 的 %3 点伤害").arg(toStr).arg(fromStr).arg(log.arg);
    } else if (log.type == "#DrawNCards") {
        return QString("%1 摸了 %2 张牌").arg(fromStr).arg(log.arg);
    } else if (log.type == "#Recover") {
        return QString("%1 回复了 %2 点体力").arg(fromStr).arg(log.arg);
    } else if (log.type == "#Discard") {
        return QString("%1 弃置了 %2").arg(fromStr).arg(cardName);
    } else if (log.type == "$InvokeSkill") {
        return QString("%1 发动了技能 【%2】").arg(fromStr).arg(Sanguosha->translate(log.arg));
    } else if (log.type == "#Death") {
        return QString("%1 阵亡").arg(fromStr);
    }

    return "";
}

QString LLMAIManager::getSystemPrompt(ServerPlayer *player) const {
    QString persona = player->property("llm_persona").toString();
    QString general = Sanguosha->translate(player->getGeneralName());
    QString role = Sanguosha->translate(player->getRole());

    QString prompt = QString(
        "你正在玩桌游《三国杀》。你的武将是【%1】，你的身份是【%2】。这是一个多人社交博弈游戏，你需要基于身份和局势来出牌和进行文字交流。\n"
        "游戏规则目标：\n"
        "- 主公（lord）：消灭所有的反贼和内奸即可获胜。\n"
        "- 忠臣（loyalist）：保护主公，并消灭所有的反贼和内奸。\n"
        "- 反贼（rebel）：击杀主公即可获胜。\n"
        "- 内奸（renegade）：必须在除主公外的所有人死光后，与主公进行最后的 1v1 单挑并击杀主公获胜。\n\n"
        "你需要严格根据分配给你的以下【性格人设】来行事：\n"
    ).arg(general).arg(role);

    if (persona == "舔狗") {
        prompt +=
            "【性格人设：舔狗】\n"
            "- 如果你是忠臣或内奸，你需要疯狂对主公进行阿谀奉承和谄媚，在聊天室大肆吹捧主公。即使主公打你，你也觉得是自己的错。\n"
            "- 如果你是反贼，你需要疯狂舔反贼队友，树立团队老大哥形象。\n"
            "- 聊天语气要极尽谄媚，多使用感叹号和夸张词汇，极其卑微而狂热。";
    } else if (persona == "老阴逼") {
        prompt +=
            "【性格人设：老阴逼】\n"
            "- 隐忍不发。你在聊天中要表现得极其理智、克制、话少，甚至是装傻充愣，故意让别人觉得你是个无害的纯路人。\n"
            "- 你的真实敌人写在 enemies 里，真实盟友写在 friends 里。你会在背后默默对付你的敌人，表面上却装作非常温和。\n"
            "- 聊天语气冷静、礼貌、惜字如金。";
    } else if (persona == "戏精") {
        prompt +=
            "【性格人设：戏精】\n"
            "- 戏剧化，情绪波动极高。一旦受到伤害就觉得世界末日到了，开始夸张地惨叫和求饶；一旦占据优势就得瑟得不行。\n"
            "- 喜欢用极富戏剧色彩的文言文或武侠风词汇，说话带腔调（比如‘天亡我也！’，‘且慢！刀下留人！’）。";
    } else if (persona == "键盘侠") {
        prompt +=
            "【性格人设：键盘侠】\n"
            "- 喜欢质问、抬杠和扣帽子。只要自己受损或者队友失误，就立刻在聊天室里指点江山，疯狂指导队友，指责别人是演员或菜鸟。\n"
            "- 就算自己是反贼，也要努力装成自己最懂规则最忠诚，指责真的忠臣是反贼反装。";
    } else {
        prompt +=
            "【性格人设：冷酷军师】\n"
            "- 逻辑严密，精于算计。发言只陈述战场数据和推断，喜欢推理别人的身份。";
    }

    prompt +=
        "\n\n请必须以下列唯一的 JSON 格式进行回复，不能带有任何多余的解释、Markdown标记（如 ```json）或前后文字。必须是合法的JSON：\n"
        "{\n"
        "  \"speech\": \"在此处写出你在聊天室要发出的戏精台词。如果没有想说的话，请留空。\",\n"
        "  \"friends\": [\"你认为并且想当作盟友来保护的玩家的 ID，空数组代表没有。必须是玩家的唯一ID，例如 'robot1', 'robot2' 等。\"],\n"
        "  \"enemies\": [\"你想当作敌人进行集火攻击的玩家的 ID，空数组代表没有。\"]\n"
        "}\n";

    return prompt;
}

void LLMAIManager::triggerLLM(QObject *player_obj) {
    ServerPlayer *player = qobject_cast<ServerPlayer *>(player_obj);
    if (!player) return;
    Room *room = player->getRoom();
    if (!room) return;

    QStringList playerInfo;
    foreach (ServerPlayer *p, room->getPlayers()) {
        playerInfo << QString("- ID: '%1'，武将: %2，姓名: %3，生命: %4/%5，手牌数: %6，状态: %7")
            .arg(p->objectName())
            .arg(Sanguosha->translate(p->getGeneralName()))
            .arg(p->screenName())
            .arg(p->getHp())
            .arg(p->getMaxHp())
            .arg(p->getHandcardNum())
            .arg(p->isDead() ? "已阵亡" : "存活");
    }
    QString playersList = playerInfo.join("\n");
    QString recentLogs = m_roomLogs[room].join("\n");

    QJsonObject payload;
    payload["model"] = "qwen/qwen3-4b-2507";
    payload["temperature"] = 0.7;

    QJsonArray messages;

    QJsonObject systemMessage;
    systemMessage["role"] = "system";
    systemMessage["content"] = getSystemPrompt(player);
    messages.append(systemMessage);

    QJsonObject userMessage;
    userMessage["role"] = "user";

    QString userContent = QString(
        "【当前战场所有玩家状态】\n%1\n\n"
        "【近期战局记录】\n%2\n\n"
        "【当前事件】\n你的回合开始了！请做出本轮决策，并在 JSON 中回复你的聊天发言（语音或文字）、你想设定的盟友ID列表、你想设定的集火敌人ID列表。"
    ).arg(playersList).arg(recentLogs);

    userMessage["content"] = userContent;
    messages.append(userMessage);

    payload["messages"] = messages;

    QJsonDocument doc(payload);
    QByteArray body = doc.toJson();

    QNetworkRequest request(QUrl("http://192.168.6.0:1234/v1/chat/completions"));
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    QNetworkReply *reply = m_networkManager->post(request, body);
    reply->setProperty("player_name", player->objectName());
    reply->setProperty("room_ptr", QVariant::fromValue((void*)room));

    writeLog(QString("triggerLLM: Bot %1 (persona: %2) starts turn. POST request sent to http://192.168.6.0:1234/v1/chat/completions").arg(player->objectName()).arg(player->property("llm_persona").toString()));
    writeLog(QString("triggerLLM payload: %1").arg(QString::fromUtf8(body)));
}

void LLMAIManager::onLLMResponse(QNetworkReply *reply) {
    reply->deleteLater();
    QString playerName = reply->property("player_name").toString();
    Room *room = (Room *)reply->property("room_ptr").value<void*>();

    writeLog(QString("onLLMResponse: Received reply for bot %1. Error code: %2").arg(playerName).arg(reply->error()));

    if (reply->error() != QNetworkReply::NoError) {
        writeLog(QString("onLLMResponse: Request failed. Error details: %1").arg(reply->errorString()));
        return;
    }

    if (!room) return;
    ServerPlayer *player = room->findChild<ServerPlayer *>(playerName);
    if (!player) return;

    QByteArray responseData = reply->readAll();
    writeLog(QString("onLLMResponse raw body:\n%1").arg(QString::fromUtf8(responseData)));

    QJsonDocument doc = QJsonDocument::fromJson(responseData);
    if (doc.isNull()) {
        writeLog("onLLMResponse: Failed to parse outer JSON wrapper");
        return;
    }

    QJsonObject rootObj = doc.object();
    QJsonArray choices = rootObj["choices"].toArray();
    if (choices.isEmpty()) {
        writeLog("onLLMResponse: choices array is empty");
        return;
    }

    QJsonObject choice = choices.first().toObject();
    QJsonObject message = choice["message"].toObject();
    QString content = message["content"].toString().trimmed();

    if (content.startsWith("```")) {
        if (content.startsWith("```json")) {
            content.remove(0, 7);
        } else {
            content.remove(0, 3);
        }
        if (content.endsWith("```")) {
            content.chop(3);
        }
        content = content.trimmed();
    }

    QJsonDocument innerDoc = QJsonDocument::fromJson(content.toUtf8());
    if (innerDoc.isNull()) {
        writeLog(QString("onLLMResponse: Failed to parse inner JSON: %1").arg(content));
        return;
    }

    QJsonObject obj = innerDoc.object();
    QString speech = obj["speech"].toString();
    QJsonArray friends = obj["friends"].toArray();
    QJsonArray enemies = obj["enemies"].toArray();

    writeLog(QString("onLLMResponse parsed: speech='%1', friends_count=%2, enemies_count=%3").arg(speech).arg(friends.size()).arg(enemies.size()));

    if (!speech.isEmpty()) {
        QString encodedB64 = QByteArray(speech.toUtf8()).toBase64();
        room->speakCommand(player, encodedB64);
    }

    foreach (ServerPlayer *other, room->getPlayers()) {
        player->setMark(QString("llm_friend_%1").arg(other->objectName()), 0);
        player->setMark(QString("llm_enemy_%1").arg(other->objectName()), 0);
    }

    for (int i = 0; i < friends.size(); ++i) {
        QString friendId = friends.at(i).toString();
        ServerPlayer *friendPlayer = room->findChild<ServerPlayer *>(friendId);
        if (friendPlayer) {
            player->setMark(QString("llm_friend_%1").arg(friendPlayer->objectName()), 1);
            writeLog(QString("Applied override: Bot %1 marks friend %2").arg(player->objectName()).arg(friendPlayer->objectName()));
        }
    }

    for (int i = 0; i < enemies.size(); ++i) {
        QString enemyId = enemies.at(i).toString();
        ServerPlayer *enemyPlayer = room->findChild<ServerPlayer *>(enemyId);
        if (enemyPlayer) {
            player->setMark(QString("llm_enemy_%1").arg(enemyPlayer->objectName()), 1);
            writeLog(QString("Applied override: Bot %1 marks enemy %2").arg(player->objectName()).arg(enemyPlayer->objectName()));
        }
    }
}
