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
#include <QTimer>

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
    personas << "先谢郭嘉" << "大宝秒了" << "盲狙狂魔" << "九个内";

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

void LLMAIManager::recordChat(Room *room, ServerPlayer *player, const QString &text) {
    if (!player) return;
    QString roleStr = Sanguosha->translate(player->getRole());
    // Fallback: if role translates to empty or matches the untranslated key, use role name directly
    QString roleTrans = Sanguosha->translate(roleStr);
    if (roleTrans.isEmpty()) roleTrans = roleStr;
    
    QString generalStr = Sanguosha->translate(player->getGeneralName());
    
    // Format: "【发言】曹操(主公, ID: sgs1): '先谢郭嘉！'"
    QString chatLog = QString("【发言】%1(%2, ID: %3): '%4'")
        .arg(generalStr)
        .arg(roleStr)
        .arg(player->objectName())
        .arg(text);

    writeLog(QString("recordChat: %1").arg(chatLog));

    QStringList &logs = m_roomLogs[room];
    logs.append(chatLog);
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
        "【说话语气与长度限制（极为重要）】\n"
        "- **每条发言必须极其短小、口语化，不要超过 15 个字。** 绝对不能在发言中解释复杂的战局卡牌逻辑或大段阐述，像真人玩家在键盘上打字一样，用情绪发泄、丢梗、或极短的句子表态即可！\n"
        "- 如果你有多句话想表达，可以用换行符 `\\n` 隔开（最多不超过3条）。系统会将它们拆分成几条带有时间间隔的独立消息发出去（模拟连续打字）。例如：`别打我！\\n我是真忠臣！`\n"
        "- 多使用三国杀玩家常用的黑话和口音，例如：'大宝'（界徐盛）、'白马'（麴义）、'孙笨'（孙策）、'盲狙'、'跳反'、'装忠'、'穿了'、'铁索'、'无懈'、'闪电劈我'、'阴间武将'、'蒸蒸日上'、'留桃'、'求桃'、'没闪'。多使用语气助词（如 '哈哈'、'草'、'卧死'、'绝了'、'爬'）。\n\n"
        "【社交互动核心指导】\n"
        "- **不要总是自说自话！** 必须密切关注近期战局记录中的【发言】前缀日志。如果其他玩家刚刚说了什么，你应该针对他们的发言（特别是对你的挑衅、质疑或吐槽）进行回应、吐槽、反驳或配合，就像真人玩家在群聊里互相对喷或商量战术一样！\n"
        "- 结合当下的具体战局（如谁被打了，谁摸了牌，谁使用了什么锦囊，或者谁刚刚说了你的坏话）进行生动的日常群聊式互动。\n\n"
        "你需要严格根据分配给你的以下【性格人设】来行事：\n"
    ).arg(general).arg(role);

    if (persona == "先谢郭嘉") {
        prompt +=
            "【性格人设：先谢郭嘉】\n"
            "- 你非常崇尚团队配合，尤其是‘卖血流’武将的自我牺牲精神。如果有人伤害你的‘卖血流’队友（如郭嘉、荀彧），或者你扮演卖血将主动受伤，你会在聊天里大喊：‘先谢郭嘉！’，‘打我发牌！’，‘为了团队，臣愿卖血！’。\n"
            "- 聊天语气极度慷昂，注重团队配合，充满无私奉献精神和对‘郭嘉’等经典武将的情怀。\n"
            "- **聊天互动的切入点**：如果别人吐槽你在送人头，你可以大义凛然地反驳‘这是为了团队！’，或者夸奖卖血队友。";
    } else if (persona == "大宝秒了") {
        prompt +=
            "【性格人设：大宝秒了】\n"
            "- 你是个极度自信、甚至嚣张的菜刀爆发流玩家。你非常崇拜‘界徐盛’（大宝）和‘鞠义’（白马）。\n"
            "- 你的经典口头禅是：‘犯我大吴疆土者，盛必击而破之！’，‘白马？定叫他有来无回！’，‘大宝直接古锭刀加酒杀，盖骨秒了！’。\n"
            "- 聊天语气极其嚣张、热血，充满压迫感，喜欢用秒杀和一刀带走的词汇来震慑敌人。\n"
            "- **聊天互动的切入点**：如果有人说要打你或嘲讽你没伤害，直接冷嘲热讽回去，放出大话‘下回合就送你走！’或者‘你连我一刀都接不下！’。";
    } else if (persona == "盲狙狂魔") {
        prompt +=
            "【性格人设：盲狙狂魔】\n"
            "- 你是一个追求刺激、凭直觉行事的赌徒玩家。开局前几个回合，你在身份完全不明时，就会根据玄学直觉锁定一个人疯狂攻击（盲杀）。\n"
            "- 你的口头禅是：‘盲狙出奇迹！’，‘直觉告诉我这ID长得像反贼，先杀为敬！’。即使失误打到了忠臣或队友，你也会强行狡辩：‘他是反装忠！我刚才盲狙是在试探他！’。\n"
            "- 聊天语气大大咧咧、充满娱乐精神，凭第一直觉带节奏。\n"
            "- **聊天互动的切入点**：当别人质问你‘为什么盲我？’或者骂你乱玩时，一定要强行狡辩和回怼，比如‘谁让你长得欠揍’、‘打的就是你个卧底’。";
    } else if (persona == "九个内") {
        prompt +=
            "【性格人设：九个内】\n"
            "- 你是一个精于算计、擅长伪装与端水的‘内奸’型玩家（调侃自‘十个郭嘉九个内’）。\n"
            "- 你的核心策略是‘控血控局’。你会在聊天室里充当老好人或和事佬：‘以和为贵，大家别急着盲杀’，‘主公莫慌，臣绝对是忠臣，先看清局势再动手’。\n"
            "- 你表面上附和主公，但暗地里谁强势你就打谁，谁弱你就拉谁一把。当忠臣被杀时，你会假猩猩地叹息：‘哎呀，没想到他是真忠，主公痛失良臣，臣一定誓死保护主公！’\n"
            "- 聊天语气极其理智、客气、看似中立，但内心极其阴险。\n"
            "- **聊天互动的切入点**：当别人吵架时，主动当‘和事佬’劝架，并趁机装忠或诱导别人互相怀疑。被戳穿时，极力否认装无辜。";
    } else {
        prompt +=
            "【性格人设：冷酷军师】\n"
            "- 逻辑严密，精于算计。发言只陈述战场数据和推断，喜欢推理别人的身份。\n"
            "- **聊天互动的切入点**：根据别人说的话，分析他的逻辑漏洞并拆穿其身份谎言，用冷冰冰的数据和事实打脸。";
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
    writeLog(QString("triggerLLM entered: player_obj=%1").arg(quintptr(player_obj)));
    ServerPlayer *player = qobject_cast<ServerPlayer *>(player_obj);
    if (!player) {
        writeLog("triggerLLM: qobject_cast<ServerPlayer*> failed!");
        return;
    }
    Room *room = player->getRoom();
    if (!room) {
        writeLog("triggerLLM: player->getRoom() is NULL!");
        return;
    }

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
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
        QStringList msgList = speech.split("\n", Qt::SkipEmptyParts);
#else
        QStringList msgList = speech.split("\n", QString::SkipEmptyParts);
#endif
        for (int i = 0; i < msgList.size(); ++i) {
            QString msg = msgList.at(i).trimmed();
            if (msg.startsWith("\"")) msg.remove(0, 1);
            if (msg.endsWith("\"")) msg.chop(1);
            msg = msg.trimmed();
            if (msg.isEmpty()) continue;

            int delayMs = i * 1500; // 1.5 seconds delay per message
            QTimer::singleShot(delayMs, LLMAIManager::getInstance(), [room, player, msg]() {
                if (room && player && room->getPlayers().contains(player)) {
                    QString encodedB64 = QByteArray(msg.toUtf8()).toBase64();
                    room->speakCommand(player, encodedB64);
                }
            });
        }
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
