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
#include <QPointer>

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

    triggerLivingReaction(room, log, translated);
    triggerDeadSpectator(room);
}

void LLMAIManager::recordChat(Room *room, ServerPlayer *player, const QString &text) {
    if (!player) return;
    QString generalStr = Sanguosha->translate(player->getGeneralName());
    QString chatLog = QString("【发言】%1(ID: %2): '%3'")
        .arg(generalStr)
        .arg(player->objectName())
        .arg(text);

    writeLog(QString("recordChat: %1").arg(chatLog));

    QStringList &logs = m_roomLogs[room];
    logs.append(chatLog);
    while (logs.size() > 30) {
        logs.removeFirst();
    }

    if (player->getState() != "robot") {
        QList<ServerPlayer *> candidates;
        foreach (ServerPlayer *p, room->getAlivePlayers()) {
            if (p->getState() == "robot"
                && !m_pendingPlayers.contains(p->objectName())
                && !m_scheduledPlayers.contains(p->objectName()))
                candidates.append(p);
        }

        if (!candidates.isEmpty() && qrand() % 100 < 80) {
            ServerPlayer *responder = candidates.at(qrand() % candidates.size());
            scheduleReaction(responder, QString("玩家 %1 刚在聊天室说：%2")
                             .arg(player->screenName()).arg(text), 500 + qrand() % 1400);
            candidates.removeOne(responder);
        }
        if (!candidates.isEmpty() && qrand() % 100 < 18) {
            ServerPlayer *responder = candidates.at(qrand() % candidates.size());
            scheduleReaction(responder, QString("聊天室正在讨论：%1").arg(text), 1800 + qrand() % 2200);
        }
    }

    triggerDeadSpectator(room);
}

void LLMAIManager::scheduleReaction(ServerPlayer *player, const QString &event, int delayMs) {
    if (!player || m_pendingPlayers.contains(player->objectName())
        || m_scheduledPlayers.contains(player->objectName())) return;

    const QString playerName = player->objectName();
    qint64 lastSpeak = m_playerLastSpeakTime.value(playerName, 0);
    if (QDateTime::currentMSecsSinceEpoch() - lastSpeak < 6000) return;

    m_scheduledPlayers.insert(playerName);
    QPointer<ServerPlayer> guardedPlayer(player);
    QTimer::singleShot(delayMs, this, [this, guardedPlayer, playerName, event]() {
        if (!m_scheduledPlayers.remove(playerName)) return;
        if (!guardedPlayer || m_pendingPlayers.contains(playerName)) return;
        m_playerTriggerContext[playerName] = event;
        triggerLLM(guardedPlayer.data());
    });
}

void LLMAIManager::triggerLivingReaction(Room *room, const LogMessage &log, const QString &event) {
    if (!room || (log.type != "#Damage" && log.type != "#Death")) return;

    QList<ServerPlayer *> candidates;
    if (log.type == "#Damage") {
        foreach (ServerPlayer *p, log.to) {
            if (p && p->isAlive() && p->getState() == "robot") candidates.append(p);
        }
        if (log.from && log.from->isAlive() && log.from->getState() == "robot"
            && !candidates.contains(log.from) && qrand() % 100 < 25)
            candidates.append(log.from);
    } else {
        if (log.from && log.from->getState() == "robot") candidates.append(log.from);
        if (candidates.isEmpty()) {
            QList<ServerPlayer *> robots;
            foreach (ServerPlayer *p, room->getAlivePlayers())
                if (p->getState() == "robot") robots.append(p);
            if (!robots.isEmpty()) candidates.append(robots.at(qrand() % robots.size()));
        }
    }

    foreach (ServerPlayer *candidate, candidates) {
        int chance = log.type == "#Death" ? 75 : 55;
        if (qrand() % 100 < chance)
            scheduleReaction(candidate, event, 700 + qrand() % 1800);
    }
}

QString LLMAIManager::translateLog(const LogMessage &log) const {
    if (log.type.isEmpty()) return "";

    QString fromName = log.from ? log.from->getGeneralName() : "";
    QString fromStr = fromName.isEmpty() ? "" : QString("%1(ID: %2)")
        .arg(Sanguosha->translate(fromName))
        .arg(log.from->objectName());

    QStringList toStrList;
    foreach (ServerPlayer *p, log.to) {
        if (p) {
            toStrList << QString("%1(ID: %2)")
                .arg(Sanguosha->translate(p->getGeneralName()))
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
            cardName = Sanguosha->translate(card->objectName());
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
    if (general.isEmpty()) general = player->getGeneralName();
    QString role = Sanguosha->translate(player->getRole());
    if (role.isEmpty()) role = player->getRole();

    bool isDead = player->isDead();
    
    // Count alive players
    int aliveCount = 0;
    foreach (ServerPlayer *p, player->getRoom()->getPlayers()) {
        if (p->isAlive()) aliveCount++;
    }
    bool is1v1 = (aliveCount == 2);

    QString prompt;
    if (isDead) {
        prompt = QString(
            "你正在玩桌游《三国杀》。你的武将是【%1】，你的身份是【%2】。不过你已经【阵亡】了！\n"
            "你现在的身份是游戏旁观者（spectator/观战弹幕/阴间视角）。虽然你死了，但你依然可以在聊天室说话，类似于赛后吐槽或发弹幕点评战局。\n"
            "作为一个已阵亡的玩家，你的目标是根据你生前的身份来发表评论：\n"
            "- 如果你是【忠臣】（loyalist）：你为主公的安危感到极其焦急（主公快死了或者被围攻时），催促活着的忠臣加油，或者吐槽反贼无耻，甚至在主公打出漂亮操作时疯狂吹捧。\n"
            "- 如果你是【反贼】（rebel）：你作为鬼魂在旁边给活着的反贼队友加油，喝彩，或者嘲讽主公的愚蠢操作，叹息队友没能送走主公。\n"
            "- 如果你是【内奸】（renegade）：你在一旁幸灾乐祸、冷嘲热讽，笑看两败俱伤，或者吐槽这局游戏太难打，队友/对手全是演员。\n\n"
            "【说话语气与限制（极为重要）】\n"
            "- **发言必须以旁观吐槽为主，每条发言必须极其短小、口语化，不要超过 15 个字。** 绝对不能是大长句！\n"
            "- 使用幽默、调侃的弹幕口吻，多带点游戏外的调侃（如‘我先去点个外卖’，‘吃瓜看戏’，‘这波我看不懂’，‘阴间视角看你们互啄’，‘疯狂星期四v我50’）。\n"
            "- 你可以用换行符 `\\n` 隔开多条短发言（最多3条），让它分批发出来，营造连续打字效果。\n"
            "- 既然你已阵亡，你不需要进行游戏决策，回复的 JSON 中的 `friends` 和 `enemies` 请直接留空（空数组 `[]`）。\n\n"
            "你生前的性格人设是：\n"
        ).arg(general).arg(role);
    } else {
        prompt = QString(
            "你正在玩桌游《三国杀》。你的武将是【%1】，你的身份是【%2】。这是一个多人社交博弈游戏，你需要基于身份和局势来出牌和进行文字交流。\n"
            "游戏规则目标：\n"
            "- 主公（lord）：消灭所有的反贼和内奸即可获胜。\n"
            "- 忠臣（loyalist）：保护主公，并消灭所有的反贼 and 内奸。\n"
            "- 反贼（rebel）：击杀主公即可获胜。\n"
            "- 内奸（renegade）：必须在除主公外的所有人死光后，与主公进行最后的 1v1 单挑并击杀主公获胜。\n\n"
            "【说话语气与长度限制（极为重要）】\n"
            "- **每条发言必须极其短小、口语化，绝对不要超过 15 个字。** 就像真人在键盘上打字一样，多用情绪词、极短词、叹词，比如‘救救救’，‘草’，‘绝了’，‘什么鬼’，‘要死了’。\n"
            "- 如果你有多句话，可以用换行符 `\\n` 隔开（最多不超过3条）。系统会把它们拆分成连续发出的独立短消息（模拟真人打字时间差）。\n"
            "- **多聊一些游戏外的内容，使你更像个真人玩家**：比如吐槽网络延迟（‘卡死了’，‘又460了’，‘服务器是用土豆做的吗’，‘小霸王服务器红了’），聊外卖、夜宵、疯狂星期四，吐槽要写作业/加班/打卡，或者讨论游戏平衡性/吐槽武将超标（如‘大宝超标了’，‘阴间武将爬’，‘狗卡蒸蒸日上’）。\n"
            "- 多使用黑话：'大宝'（界徐盛）、'白马'（麴义）、'孙笨'（孙策）、'盲狙'、'跳反'、'装忠'、'铁索'、'无懈'、'留桃'、'求桃'、'没闪'。\n\n"
            "【社交互动核心指导】\n"
            "- 密切关注近期战局记录中的【发言】，优先回应与你有关的挑衅、质疑或配合请求。\n"
            "- 真人不会对每件事都发言。如果当前事件与你无关或没有合适的接话，把 `should_speak` 设为 false 并保持沉默。\n\n"
            "你需要严格根据分配给你的以下【性格人设】来行事：\n"
        ).arg(general).arg(role);
    }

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

    if (is1v1 && !isDead) {
        prompt += 
            "\n\n【特别紧急状态：1v1 决战对决！】\n"
            "- 现在场上只剩下你和对手进行 1v1 单挑决战！战局极其紧张。\n"
            "- **严禁重复说以前说过的台词，且绝对不要每回合都发一样的内容！**\n"
            "- 你可以表达决战的兴奋、紧张、求饶或者对敌人的挑衅，甚至聊一些搞笑的日常话题（例如‘这波手心里都是汗’，‘求大佬轻点虐’，‘打完这盘去睡觉了’，‘蒸蒸日上’）。\n";
    }

    QStringList recent = m_playerRecentSpeech.value(player->objectName());
    if (!recent.isEmpty()) {
        prompt += QString(
            "\n\n【防重复发言限制（极其重要）】\n"
            "为了确保发言的多样性和真实性，你最近说过了以下几句话（请绝对不要在本次回复中完全重复这些话，且不要总是套用相同的句式和意思！）：\n"
            "- %1\n"
        ).arg(recent.join("\n- "));
    }

    prompt +=
        "\n\n请必须以下列唯一的 JSON 格式进行回复，不能带有任何多余的解释、Markdown标记（如 ```json）或前后文字。必须是合法的JSON：\n"
        "{\n"
        "  \"should_speak\": true,\n"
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
    m_scheduledPlayers.remove(player->objectName());
    Room *room = player->getRoom();
    if (!room) {
        writeLog("triggerLLM: player->getRoom() is NULL!");
        return;
    }

    if (m_pendingPlayers.contains(player->objectName())) {
        writeLog(QString("triggerLLM: Bot %1 already has a pending LLM request. Skipping.").arg(player->objectName()));
        return;
    }
    m_pendingPlayers.insert(player->objectName());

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
    QString triggerContext = m_playerTriggerContext.take(player->objectName());
    if (triggerContext.isEmpty()) triggerContext = "轮到你的回合开始";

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
        "【当前事件】\n%3\n\n"
        "根据当前事件决定是否有必要发言。如果是你的回合，同时更新敌友判断；如果你已阵亡，`friends` 和 `enemies` 留空。"
    ).arg(playersList).arg(recentLogs).arg(triggerContext);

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

    m_pendingPlayers.remove(playerName);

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
    bool shouldSpeak = !obj.contains("should_speak") || obj["should_speak"].toBool();
    QString speech = obj["speech"].toString();
    QJsonArray friends = obj["friends"].toArray();
    QJsonArray enemies = obj["enemies"].toArray();

    writeLog(QString("onLLMResponse parsed: speech='%1', friends_count=%2, enemies_count=%3").arg(speech).arg(friends.size()).arg(enemies.size()));

    if (shouldSpeak && !speech.isEmpty()) {
        m_playerLastSpeakTime[playerName] = QDateTime::currentMSecsSinceEpoch();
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

            m_playerRecentSpeech[playerName].append(msg);
            while (m_playerRecentSpeech[playerName].size() > 4) {
                m_playerRecentSpeech[playerName].removeFirst();
            }

            int delayMs = i * 1500; // 1.5 seconds delay per message
            QTimer::singleShot(delayMs, LLMAIManager::getInstance(), [room, player, msg]() {
                if (room && player && room->getPlayers().contains(player)) {
                    QString encodedB64 = QByteArray(msg.toUtf8()).toBase64();
                    room->speakCommand(player, encodedB64);
                }
            });
        }
    }

    // Dead players don't affect tactical choices
    if (player->isDead()) return;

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

void LLMAIManager::triggerDeadSpectator(Room *room) {
    if (!room) return;
    
    QList<ServerPlayer *> dead_robots;
    foreach (ServerPlayer *p, room->getPlayers()) {
        if (p->isDead() && p->getState() == "robot") {
            dead_robots.append(p);
        }
    }
    if (dead_robots.isEmpty()) return;

    // Check random roll (8% probability)
    if (qrand() % 100 >= 8) return;

    qint64 now = QDateTime::currentMSecsSinceEpoch();

    // Enforce a global cooldown for dead spectator comments (10 seconds)
    qint64 lastGlobalDeadSpeak = m_playerLastSpeakTime.value("GLOBAL_DEAD_SPECTATOR", 0);
    if (now - lastGlobalDeadSpeak < 10000) {
        return;
    }

    // Filter dead bots by their individual cooldown (15 seconds)
    QList<ServerPlayer *> available_bots;
    foreach (ServerPlayer *p, dead_robots) {
        qint64 lastSpeak = m_playerLastSpeakTime.value(p->objectName(), 0);
        if (now - lastSpeak >= 15000 && !m_pendingPlayers.contains(p->objectName())) {
            available_bots.append(p);
        }
    }

    if (available_bots.isEmpty()) return;

    // Pick one randomly
    ServerPlayer *dead_bot = available_bots.at(qrand() % available_bots.size());
    writeLog(QString("triggerDeadSpectator: Triggering LLM for dead bot %1").arg(dead_bot->objectName()));
    
    // Set the cooldown timestamp
    m_playerLastSpeakTime["GLOBAL_DEAD_SPECTATOR"] = now;
    m_playerLastSpeakTime[dead_bot->objectName()] = now;

    // Trigger LLM asynchronously
    QMetaObject::invokeMethod(LLMAIManager::getInstance(), "triggerLLM",
                              Qt::QueuedConnection,
                              Q_ARG(QObject *, dead_bot));
}
