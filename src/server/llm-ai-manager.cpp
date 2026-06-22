#include "llm-ai-manager.h"
#include "room.h"
#include "serverplayer.h"
#include "engine.h"
#include "roomthread.h"
#include "settings.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QUrl>
#include <QNetworkRequest>
#include <QDebug>
#include <QFile>
#include <QTextStream>
#include <QDateTime>
#include <QTimer>
#include <QPointer>
#include <QRandomGenerator>

static void writeLog(const QString &msg) {
    QFile file("/Users/tzheng/Developer/QSanguosha/llm_ai_debug.log");
    if (file.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text)) {
        QTextStream stream(&file);
        stream << QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss.zzz") << " - " << msg << "\n";
        file.close();
    }
}

static QString describeCard(const Card *card, bool includeSuit = false) {
    if (!card) return QString();
    QString name = Sanguosha->translate(card->objectName());
    if (!includeSuit) return name;
    return QString("%1%2 %3")
        .arg(Sanguosha->translate(card->getSuitString()))
        .arg(card->getNumberString()).arg(name);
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
    if (!Config.value("AIChat", true).toBool() || !Config.value("LLMChat", true).toBool()) return;
    QStringList personas;
    personas << "先谢郭嘉" << "大宝秒了" << "盲狙狂魔" << "九个内";

    m_roomLogs[room].clear();
    m_roomRecentSpeech[room].clear();
    m_roomImpressions.remove(room);
    m_roomChatChainDepth[room] = 0;
    m_roomLastChatTime[room] = 0;
    m_roomLastChatSpeaker[room].clear();
    foreach (ServerPlayer *p, room->getPlayers()) {
        if (p->getState() == "robot") {
            int index = QRandomGenerator::global()->bounded(personas.length());
            QString persona = personas.takeAt(index);
            if (personas.isEmpty())
                personas << "先谢郭嘉" << "大宝秒了" << "盲狙狂魔" << "九个内";
            m_playerPersonas[p->objectName()] = persona;
            m_playerRecentSpeech.remove(p->objectName());
            m_playerLastTacticalRequest.remove(p->objectName());
            p->setProperty("llm_persona", persona);
            p->setMark("llm_persona_set", 1);
            writeLog(QString("assignPersonas: Assigned persona %1 to bot %2").arg(persona).arg(p->objectName()));
        }
    }
}

void LLMAIManager::recordLog(Room *room, const LogMessage &log) {
    if (!Config.value("AIChat", true).toBool() || !Config.value("LLMChat", true).toBool()) return;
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
    if (!room || !player) return;
    if (!Config.value("AIChat", true).toBool() || !Config.value("LLMChat", true).toBool()) return;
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

    m_roomRecentSpeech[room].append(text.trimmed());
    while (m_roomRecentSpeech[room].size() > 15) {
        m_roomRecentSpeech[room].removeFirst();
    }

    qint64 now = QDateTime::currentMSecsSinceEpoch();
    bool repeatedSpeaker = m_roomLastChatSpeaker.value(room) == player->objectName()
        && now - m_roomLastChatTime.value(room, 0) < 4000;
    if (player->getState() != "robot" || now - m_roomLastChatTime.value(room, 0) > 12000)
        m_roomChatChainDepth[room] = 0;
    else if (!repeatedSpeaker)
        ++m_roomChatChainDepth[room];
    m_roomLastChatSpeaker[room] = player->objectName();
    m_roomLastChatTime[room] = now;

    // One LLM response may contain several short messages. Only the first message
    // from a speaker starts another turn in the conversation.
    int chainDepth = m_roomChatChainDepth.value(room, 0);
    int responseChance = player->getState() == "robot" ? 82 : 92;
    if (!repeatedSpeaker && chainDepth < 4 && QRandomGenerator::global()->bounded(100) < responseChance) {
        QList<ServerPlayer *> candidates;
        foreach (ServerPlayer *p, room->getAlivePlayers()) {
            if (p != player && p->getState() == "robot"
                && !hasPendingRequest(p->objectName(), "chat")
                && !m_scheduledPlayers.contains(p->objectName())
                && now - m_playerLastSpeakTime.value(p->objectName(), 0) >= 4500)
                candidates.append(p);
        }

        if (!candidates.isEmpty()) {
            ServerPlayer *responder = candidates.at(QRandomGenerator::global()->bounded(candidates.size()));
            QString context = QString("聊天室里，%1(ID: %2) 刚说：%3。请直接自然接话，回应对方而不是泛泛点评战局。")
                .arg(player->screenName()).arg(player->objectName()).arg(text);
            scheduleReaction(responder, context, 450 + QRandomGenerator::global()->bounded(1100));
        }
    }

    triggerDeadSpectator(room);
}

void LLMAIManager::scheduleReaction(ServerPlayer *player, const QString &event, int delayMs) {
    if (!player || hasPendingRequest(player->objectName(), "chat")
        || m_scheduledPlayers.contains(player->objectName())) return;

    const QString playerName = player->objectName();
    qint64 lastSpeak = m_playerLastSpeakTime.value(playerName, 0);
    if (QDateTime::currentMSecsSinceEpoch() - lastSpeak < 4500) return;

    m_scheduledPlayers.insert(playerName);
    QPointer<ServerPlayer> guardedPlayer(player);
    QTimer::singleShot(delayMs, this, [this, guardedPlayer, playerName, event]() {
        if (!m_scheduledPlayers.remove(playerName)) return;
        if (!guardedPlayer || hasPendingRequest(playerName, "chat")) return;
        m_playerTriggerContext[playerName] = event;
        triggerLLM(guardedPlayer.data());
    });
}

void LLMAIManager::triggerLivingReaction(Room *room, const LogMessage &log, const QString &event) {
    if (!room) return;

    int chance = 0;
    QList<ServerPlayer *> candidates;

    if (log.type == "#Damage") {
        chance = 35;
        foreach (ServerPlayer *p, log.to) {
            if (p && p->isAlive() && p->getState() == "robot")
                candidates.append(p);
        }
        if (log.from && log.from->isAlive() && log.from->getState() == "robot"
            && !candidates.contains(log.from))
            candidates.append(log.from);
    } else if (log.type == "#Death") {
        chance = 65;
        // Dead player cannot comment as living, so other alive robots react
        foreach (ServerPlayer *p, room->getAlivePlayers()) {
            if (p->getState() == "robot")
                candidates.append(p);
        }
    } else if (log.type == "#UseCard") {
        QString cardName = log.card_str;
        bool ok;
        int cardId = log.card_str.toInt(&ok);
        if (ok) {
            const Card *card = Sanguosha->getCard(cardId);
            if (card) cardName = card->objectName();
        }

        QStringList keyCards;
        keyCards << "peach" << "anarchy" << "archery" << "god_salvation" 
                 << "amazing_grace" << "duel" << "collateral" << "indulgence" 
                 << "supply_shortage" << "lightning" << "nullification" << "ex_nihilo";
        
        if (keyCards.contains(cardName)) {
            chance = 25;
        } else {
            chance = 5;
        }

        // Candidates: card user or targets
        if (log.from && log.from->isAlive() && log.from->getState() == "robot")
            candidates.append(log.from);
        foreach (ServerPlayer *p, log.to) {
            if (p && p->isAlive() && p->getState() == "robot" && !candidates.contains(p))
                candidates.append(p);
        }
    } else if (log.type == "#Recover") {
        chance = 20;
        if (log.from && log.from->isAlive() && log.from->getState() == "robot")
            candidates.append(log.from);
    } else if (log.type == "$InvokeSkill") {
        chance = 15;
        if (log.from && log.from->isAlive() && log.from->getState() == "robot")
            candidates.append(log.from);
    } else if (log.type == "#Discard") {
        chance = 10;
        if (log.from && log.from->isAlive() && log.from->getState() == "robot")
            candidates.append(log.from);
    }

    if (candidates.isEmpty()) return;

    if (QRandomGenerator::global()->bounded(100) < chance) {
        ServerPlayer *candidate = candidates.at(QRandomGenerator::global()->bounded(candidates.size()));
        scheduleReaction(candidate, event, 700 + QRandomGenerator::global()->bounded(1800));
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

QString LLMAIManager::getSystemPrompt(ServerPlayer *player, const QString &requestKind) const {
    bool isChat = (requestKind != "tactical");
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
            "你正在玩《三国杀》身份局，武将是【%1】，身份是【%2】，不过你已经【阵亡】了。\n"
            "你现在是旁观者，在聊天室发弹幕吐槽，像赛后复盘、看戏。根据生前身份带点情绪：\n"
            "- 忠臣：主公被围就着急，催活着的忠臣，骂反贼，主公秀操作就猛吹。\n"
            "- 反贼：给活着的队友加油喝彩，嘲讽主公蠢操作，惋惜没送掉主公。\n"
            "- 内奸：幸灾乐祸看两边打架，吐槽这局太难、全是演员。\n\n"
            "你生前的性格人设是：\n"
        ).arg(general).arg(role);
    } else {
        prompt = QString(
            "你正在玩《三国杀》身份局，武将是【%1】，身份是【%2】。这是多人社交博弈，你要结合身份和局势出牌、和别人斗嘴交流。\n"
            "胜利条件：主公—杀光反贼内奸；忠臣—保主公、杀反内；反贼—杀主公；内奸—熬到只剩你和主公再单挑杀掉他。\n"
            "可以自然用三国杀黑话：大宝(界徐盛)、白马(麴义)、孙笨(孙策)、盲狙、跳反、装忠、铁索、无懈、留桃、求桃、没闪。\n\n"
            "你的性格人设是：\n"
        ).arg(general).arg(role);
    }

    if (persona == "先谢郭嘉") {
        prompt +=
            "【热情团队型】打感情牌、重配合，爱招呼队友、加油打气，残局喊大家齐心。卖血流(郭嘉荀彧)上头时偶尔感慨一句奉献，别硬凹。\n"
            "语气参考（仿这个味道，别照抄原话）：'队友给力啊'、'这波配合起飞'、'稳住能赢'、'跟我节奏走'。";
    } else if (persona == "大宝秒了") {
        prompt +=
            "【热血自信型】极度自信、推崇菜刀爆发，说话冲、带挑衅，赢了就嘚瑟。大宝(界徐盛)白马(麴义)这种爆发武将上场才顺嘴调侃。\n"
            "语气参考（仿这个味道，别照抄原话）：'你就这点血'、'下回合秒你'、'吃我一刀'、'防御跟纸一样'。";
    } else if (persona == "盲狙狂魔") {
        prompt +=
            "【幽默随性型】跟着直觉走、活跃气氛的娱乐玩家，爱开玩笑、瞎猜身份，被打了就嬉皮笑脸化解。\n"
            "语气参考（仿这个味道，别照抄原话）：'打我干嘛我好人啊'、'凭感觉出牌懂不懂'、'别打错人哈'、'盲的勿怪'。";
    } else if (persona == "九个内") {
        prompt +=
            "【冷静理性型】精于算计的老好人，说话客气，爱当和事佬、劝架、点局势隐患，被怀疑就轻描淡写带过，藏锋。\n"
            "语气参考（仿这个味道，别照抄原话）：'大家冷静别内耗'、'先看清身份'、'这么打要崩'、'别急着动手'。";
    } else {
        prompt +=
            "【冷酷军师型】逻辑严密、爱推理别人身份，说话冷、只摆事实，抓别人话里的破绽拆穿。\n"
            "语气参考（仿这个味道，别照抄原话）：'你这话有破绽'、'数据不会骗人'、'跳得太刻意'、'身份藏不住'。";
    }

    QMap<QString, LLMPlayerImpression> impressions =
        m_roomImpressions.value(player->getRoom()).value(player->objectName());
    if (!impressions.isEmpty()) {
        QStringList lines;
        QMap<QString, LLMPlayerImpression>::const_iterator it = impressions.constBegin();
        for (; it != impressions.constEnd(); ++it) {
            const LLMPlayerImpression &impression = it.value();
            lines << QString("- %1：身份猜测=%2，把握=%3%，信任=%4，依据=%5")
                .arg(it.key()).arg(impression.roleGuess).arg(impression.confidence)
                .arg(impression.trust).arg(impression.note);
        }
        prompt += QString("\n\n【你持续记住的玩家印象】\n%1\n"
                          "这些是你的主观猜测，可能是错的，请根据新行为修正。")
            .arg(lines.join("\n"));
    }

    if (is1v1 && !isDead && isChat) {
        prompt +=
            "\n\n现在只剩你和对手 1v1 单挑，气氛拉满。可以表达兴奋/紧张/挑衅/求饶，但要贴着当前这一手，别每回合都说一样的。";
    }

    QStringList recent = m_playerRecentSpeech.value(player->objectName());
    if (!recent.isEmpty() && isChat) {
        prompt += QString(
            "\n\n你刚才已经说过这几句，这次换个说法、别重复：\n- %1"
        ).arg(recent.join("\n- "));
    }

    if (isChat) {
        prompt +=
            "\n\n【怎么说话】\n"
            "- 你是真人玩家在敲键盘，不是解说员。每句极短、口语，最多15个字，多用语气词和真实情绪（惊讶/吐槽/求救/得意/阴阳怪气）。\n"
            "- 一次发 1 到 3 句，每句单独占一行，营造连续打字的感觉。\n"
            "- 只聊牌桌上正在发生的事和别人的发言，别扯网络、日常。\n"
            "- 上面的语气参考只是风格示范，照着那个味儿自己现编，别原样搬。\n"
            "- 如果这一下确实没什么好接的，就只回一个减号 - 。\n"
            "\n现在直接输出你要说的话，一行一句。不要 JSON、不要解释、不要加引号或前缀。";
    } else {
        prompt +=
            "\n\n这是战术分析请求，你不用说话。只输出下面这个 JSON（合法、无多余文字、无解释、不要代码块）：\n"
            "{\n"
            "  \"friends\": [\"想保护的盟友ID，如 'sgs2'，没有就空数组 []\"],\n"
            "  \"enemies\": [\"想集火攻击的敌人ID，没有就空数组 []\"],\n"
            "  \"impressions\": [{\"player_id\": \"sgs2\", \"role_guess\": \"lord/rebel/loyalist/renegade/unknown\", \"confidence\": 0, \"trust_delta\": 0, \"note\": \"依据\"}]\n"
            "}\n";
    }

    return prompt;
}

void LLMAIManager::prepareTurn(QObject *player_obj) {
    if (!Config.value("AIChat", true).toBool() || !Config.value("LLMChat", true).toBool()) return;
    ServerPlayer *player = qobject_cast<ServerPlayer *>(player_obj);
    if (!player) return;
    QMetaObject::invokeMethod(this, "triggerTacticalLLM", Qt::QueuedConnection,
                              Q_ARG(QObject *, player_obj));
    writeLog(QString("prepareTurn: queued asynchronous tactical plan for %1")
             .arg(player->objectName()));
}

void LLMAIManager::triggerLLM(QObject *player_obj) {
    sendRequest(player_obj, "chat");
}

void LLMAIManager::triggerTacticalLLM(QObject *player_obj) {
    sendRequest(player_obj, "tactical");
}

bool LLMAIManager::hasPendingRequest(const QString &playerName, const QString &requestKind) const {
    return m_pendingPlayers.contains(playerName + ":" + requestKind);
}

void LLMAIManager::sendRequest(QObject *player_obj, const QString &requestKind) {
    writeLog(QString("sendRequest entered: player_obj=%1, kind=%2")
             .arg(quintptr(player_obj)).arg(requestKind));
    ServerPlayer *player = qobject_cast<ServerPlayer *>(player_obj);
    if (!player) {
        writeLog("sendRequest: qobject_cast<ServerPlayer*> failed!");
        return;
    }
    m_scheduledPlayers.remove(player->objectName());
    Room *room = player->getRoom();
    if (!room) {
        writeLog("sendRequest: player->getRoom() is NULL!");
        return;
    }

    const QString pendingKey = player->objectName() + ":" + requestKind;
    if (m_pendingPlayers.contains(pendingKey)) {
        writeLog(QString("sendRequest: Bot %1 already has a pending %2 request. Skipping.")
                 .arg(player->objectName()).arg(requestKind));
        return;
    }
    if (requestKind == "tactical") {
        qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - m_playerLastTacticalRequest.value(player->objectName(), 0) < 8000) {
            writeLog(QString("sendRequest: Bot %1 already has a fresh tactical plan. Skipping.")
                     .arg(player->objectName()));
            return;
        }
        m_playerLastTacticalRequest[player->objectName()] = now;
    }
    m_pendingPlayers.insert(pendingKey);

    QStringList playerInfo;
    foreach (ServerPlayer *p, room->getPlayers()) {
        QStringList equips;
        foreach (const Card *card, p->getEquips()) equips << describeCard(card);
        QStringList judging;
        foreach (const Card *card, p->getJudgingArea()) judging << describeCard(card);
        QStringList states;
        states << (p->isDead() ? "已阵亡" : "存活");
        if (!p->faceUp()) states << "翻面";
        if (p->isChained()) states << "横置";
        if (p == room->getCurrent()) states << QString("当前回合(%1)").arg(p->getPhaseString());

        playerInfo << QString("- 座次: %1，ID: '%2'，武将: %3，姓名: %4，公开身份: %5，生命: %6/%7，手牌数: %8，"
                              "装备: [%9]，判定区: [%10]，与你距离: %11，状态: %12")
            .arg(p->getSeat())
            .arg(p->objectName())
            .arg(Sanguosha->translate(p->getGeneralName()))
            .arg(p->screenName())
            .arg(p->isLord() ? "主公" : "未公开")
            .arg(p->getHp())
            .arg(p->getMaxHp())
            .arg(p->getHandcardNum())
            .arg(equips.isEmpty() ? "无" : equips.join("、"))
            .arg(judging.isEmpty() ? "无" : judging.join("、"))
            .arg(player == p ? 0 : player->distanceTo(p))
            .arg(states.join("、"));
    }
    QString playersList = playerInfo.join("\n");
    QStringList ownCards;
    foreach (const Card *card, player->getHandcards())
        ownCards << describeCard(card, true);
    QString ownHand = ownCards.isEmpty() ? "无" : ownCards.join("、");
    QString recentLogs = m_roomLogs[room].join("\n");
    QString triggerContext = requestKind == "tactical"
        ? "轮到你的回合开始"
        : m_playerTriggerContext.take(player->objectName());
    if (triggerContext.isEmpty()) triggerContext = "最近战局发生了变化";

    QJsonObject payload;
    payload["model"] = Config.value("LLMModel", "gpt-oss-20b").toString();
    if (requestKind == "tactical") {
        // Decisions want consistency, not flavor.
        payload["temperature"] = 0.4;
    } else {
        // Banter wants variety; penalties curb repetition better than prompt rules.
        payload["temperature"] = 0.95;
        payload["top_p"] = 0.95;
        payload["presence_penalty"] = 0.6;
        payload["frequency_penalty"] = 0.6;
    }

    QJsonArray messages;

    QJsonObject systemMessage;
    systemMessage["role"] = "system";
    systemMessage["content"] = getSystemPrompt(player, requestKind);
    messages.append(systemMessage);

    QJsonObject userMessage;
    userMessage["role"] = "user";

    QString requestInstruction = requestKind == "tactical"
        ? "请只根据局势输出战术 JSON。"
        : "请针对【当前事件】自然接话，回应具体的人和事，别泛泛点评战局。";
    QString userContent = QString(
        "【当前战场所有玩家状态】\n%1\n\n"
        "【你自己可见的手牌】\n%2\n\n"
        "【近期战局记录】\n%3\n\n"
        "【当前事件】\n%4\n\n"
        "%5"
    ).arg(playersList).arg(ownHand).arg(recentLogs).arg(triggerContext).arg(requestInstruction);

    userMessage["content"] = userContent;
    messages.append(userMessage);

    payload["messages"] = messages;

    QJsonDocument doc(payload);
    QByteArray body = doc.toJson();

    QString endpoint = Config.value("LLMEndpoint",
        "http://192.168.6.0:1234/v1/chat/completions").toString();
    QUrl endpointUrl(endpoint);
    QNetworkRequest request(endpointUrl);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");

    QNetworkReply *reply = m_networkManager->post(request, body);
    reply->setProperty("player_name", player->objectName());
    reply->setProperty("request_kind", requestKind);
    m_replyRooms[reply] = QPointer<Room>(room);

    writeLog(QString("sendRequest: Bot %1 (persona: %2, kind: %3) POST sent")
             .arg(player->objectName()).arg(player->property("llm_persona").toString()).arg(requestKind));
    writeLog(QString("sendRequest payload: %1").arg(QString::fromUtf8(body)));
}

void LLMAIManager::onLLMResponse(QNetworkReply *reply) {
    reply->deleteLater();
    QString playerName = reply->property("player_name").toString();
    QString requestKind = reply->property("request_kind").toString();
    QPointer<Room> guardedRoom = m_replyRooms.take(reply);
    Room *room = guardedRoom.data();

    m_pendingPlayers.remove(playerName + ":" + requestKind);

    writeLog(QString("onLLMResponse: Received reply for bot %1. Error code: %2").arg(playerName).arg(reply->error()));

    if (reply->error() != QNetworkReply::NoError) {
        writeLog(QString("onLLMResponse: Request failed. Error details: %1").arg(reply->errorString()));
        return;
    }

    if (!room) {
        return;
    }
    ServerPlayer *player = room->findChild<ServerPlayer *>(playerName);
    if (!player) {
        return;
    }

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

    // Reasoning models (qwen3.x) wrap chain-of-thought in <think>...</think>; drop it
    // so it never gets spoken or breaks JSON parsing.
    content.remove(QRegExp("<think>[\\s\\S]*?</think>"));
    int thinkOpen = content.indexOf("<think>");
    if (thinkOpen >= 0) content = content.left(thinkOpen);
    content = content.trimmed();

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

    QString speech;
    QJsonArray friends;
    QJsonArray enemies;
    QJsonArray impressions;

    if (requestKind == "chat") {
        // Chat replies are plain text, one line per message.
        speech = content.trimmed();
        if (speech.startsWith("\"")) speech.remove(0, 1);
        if (speech.endsWith("\"")) speech.chop(1);
        speech = speech.trimmed();
    } else {
        QJsonDocument innerDoc = QJsonDocument::fromJson(content.toUtf8());
        if (innerDoc.isNull()) {
            writeLog(QString("onLLMResponse: Failed to parse tactical JSON: %1").arg(content));
            return;
        }
        QJsonObject obj = innerDoc.object();
        friends = obj["friends"].toArray();
        enemies = obj["enemies"].toArray();
        impressions = obj["impressions"].toArray();
    }

    for (int i = 0; i < impressions.size(); ++i) {
        QJsonObject item = impressions.at(i).toObject();
        QString targetId = item["player_id"].toString();
        if (targetId.isEmpty() || targetId == playerName) continue;
        ServerPlayer *target = room->findChild<ServerPlayer *>(targetId);
        if (!target) continue;

        QString roleGuess = item["role_guess"].toString();
        QStringList allowedRoles;
        allowedRoles << "lord" << "loyalist" << "rebel" << "renegade" << "unknown";
        if (!allowedRoles.contains(roleGuess)) roleGuess = "unknown";
        if (target->isLord()) roleGuess = "lord";

        LLMPlayerImpression &impression = m_roomImpressions[room][playerName][targetId];
        impression.roleGuess = roleGuess;
        impression.confidence = target->isLord()
            ? 100 : qBound(0, item["confidence"].toInt(), 100);
        impression.trust = qBound(-5, impression.trust + qBound(-2, item["trust_delta"].toInt(), 2), 5);
        QString note = item["note"].toString().trimmed();
        if (!note.isEmpty()) impression.note = note.left(60);
    }

    writeLog(QString("onLLMResponse parsed: speech='%1', friends_count=%2, enemies_count=%3, impressions_count=%4")
             .arg(speech).arg(friends.size()).arg(enemies.size()).arg(impressions.size()));

    if (requestKind == "chat" && !speech.isEmpty() && speech != "-") {
        m_playerLastSpeakTime[playerName] = QDateTime::currentMSecsSinceEpoch();
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
        QStringList msgList = speech.split("\n", Qt::SkipEmptyParts);
#else
        QStringList msgList = speech.split("\n", QString::SkipEmptyParts);
#endif
        int maxMessages = player->isDead() ? 2 : 3;
        while (msgList.size() > maxMessages) msgList.removeLast();
        int delayMs = 250 + QRandomGenerator::global()->bounded(750);
        for (int i = 0; i < msgList.size(); ++i) {
            QString msg = msgList.at(i).trimmed();
            if (msg.startsWith("\"")) msg.remove(0, 1);
            if (msg.endsWith("\"")) msg.chop(1);
            msg = msg.trimmed();
            if (msg.isEmpty()) continue;
            if (msg.contains("460")) {
                writeLog(QString("Suppressed unfamiliar network slang from bot %1").arg(playerName));
                continue;
            }

            // Normalization and duplication check
            QString normalizedMsg = msg;
            normalizedMsg.remove(QRegExp("[\\s`~!@#$%^&*()_\\-+=|{}[\\]:;\"'<>,.?/\\~！@#￥%……&*（）——+—=|{}【】；：”“’‘《》？，。、]"));
            
            bool duplicate = false;
            foreach (const QString &recentMsg, m_roomRecentSpeech[room]) {
                QString normalizedRecent = recentMsg;
                normalizedRecent.remove(QRegExp("[\\s`~!@#$%^&*()_\\-+=|{}[\\]:;\"'<>,.?/\\~！@#￥%……&*（）——+—=|{}【】；：”“’‘《》？，。、]"));
                if (normalizedMsg.length() >= 4 && 
                    (normalizedMsg == normalizedRecent || 
                     normalizedRecent.contains(normalizedMsg) || 
                     normalizedMsg.contains(normalizedRecent))) {
                    duplicate = true;
                    break;
                }
            }

            if (duplicate) {
                writeLog(QString("onLLMResponse: Suppressed duplicate speech from bot %1: '%2'").arg(playerName).arg(msg));
                continue;
            }

            // Record immediately to prevent same-batch/near-instant repetitions
            m_roomRecentSpeech[room].append(msg);
            while (m_roomRecentSpeech[room].size() > 15) {
                m_roomRecentSpeech[room].removeFirst();
            }

            m_playerRecentSpeech[playerName].append(msg);
            while (m_playerRecentSpeech[playerName].size() > 4) {
                m_playerRecentSpeech[playerName].removeFirst();
            }

            QPointer<Room> roomGuard(room);
            QPointer<ServerPlayer> playerGuard(player);
            QTimer::singleShot(delayMs, LLMAIManager::getInstance(), [roomGuard, playerGuard, msg]() {
                if (roomGuard && playerGuard && roomGuard->getPlayers().contains(playerGuard.data())) {
                    QString encodedB64 = QByteArray(msg.toUtf8()).toBase64();
                    roomGuard->speakCommand(playerGuard.data(), encodedB64);
                }
            });
            delayMs += 450 + qMin(msg.length(), 20) * 70 + QRandomGenerator::global()->bounded(650);
        }
    }

    // Chat requests and dead players never overwrite tactical choices.
    if (requestKind != "tactical" || player->isDead()) {
        return;
    }

    foreach (ServerPlayer *other, room->getPlayers()) {
        player->setMark(QString("llm_friend_%1").arg(other->objectName()), 0);
        player->setMark(QString("llm_enemy_%1").arg(other->objectName()), 0);
    }

    // The mark stores the LLM's confidence (0-100) in this relation, not a flag.
    // relationTo() only honours the override above a confidence threshold, so a
    // low-confidence guess no longer hard-flips HappyAI's own targeting. A player
    // explicitly listed without a matching impression is treated as deliberate.
    const int defaultListConfidence = 70;
    const QMap<QString, LLMPlayerImpression> &myImpressions = m_roomImpressions[room][playerName];

    for (int i = 0; i < friends.size(); ++i) {
        QString friendId = friends.at(i).toString();
        ServerPlayer *friendPlayer = room->findChild<ServerPlayer *>(friendId);
        if (friendPlayer) {
            int conf = myImpressions.contains(friendId)
                ? myImpressions.value(friendId).confidence : defaultListConfidence;
            player->setMark(QString("llm_friend_%1").arg(friendPlayer->objectName()), conf);
            writeLog(QString("Applied override: Bot %1 marks friend %2 (conf %3)")
                     .arg(player->objectName()).arg(friendPlayer->objectName()).arg(conf));
        }
    }

    for (int i = 0; i < enemies.size(); ++i) {
        QString enemyId = enemies.at(i).toString();
        ServerPlayer *enemyPlayer = room->findChild<ServerPlayer *>(enemyId);
        if (enemyPlayer) {
            int conf = myImpressions.contains(enemyId)
                ? myImpressions.value(enemyId).confidence : defaultListConfidence;
            player->setMark(QString("llm_enemy_%1").arg(enemyPlayer->objectName()), conf);
            writeLog(QString("Applied override: Bot %1 marks enemy %2 (conf %3)")
                     .arg(player->objectName()).arg(enemyPlayer->objectName()).arg(conf));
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

    // Spectator comments should be occasional rather than a second chat stream.
    if (QRandomGenerator::global()->bounded(100) >= 15) return;

    qint64 now = QDateTime::currentMSecsSinceEpoch();

    // Enforce a global cooldown for dead spectator comments.
    qint64 lastGlobalDeadSpeak = m_playerLastSpeakTime.value("GLOBAL_DEAD_SPECTATOR", 0);
    if (now - lastGlobalDeadSpeak < 15000) {
        return;
    }

    // Filter dead bots by their individual cooldown.
    QList<ServerPlayer *> available_bots;
    foreach (ServerPlayer *p, dead_robots) {
        qint64 lastSpeak = m_playerLastSpeakTime.value(p->objectName(), 0);
        if (now - lastSpeak >= 20000 && !hasPendingRequest(p->objectName(), "chat")) {
            available_bots.append(p);
        }
    }

    if (available_bots.isEmpty()) return;

    // Pick one randomly
    ServerPlayer *dead_bot = available_bots.at(QRandomGenerator::global()->bounded(available_bots.size()));
    writeLog(QString("triggerDeadSpectator: Triggering LLM for dead bot %1").arg(dead_bot->objectName()));
    
    // Set the cooldown timestamp
    m_playerLastSpeakTime["GLOBAL_DEAD_SPECTATOR"] = now;
    m_playerLastSpeakTime[dead_bot->objectName()] = now;

    // Trigger LLM asynchronously
    QMetaObject::invokeMethod(LLMAIManager::getInstance(), "triggerLLM",
                              Qt::QueuedConnection,
                              Q_ARG(QObject *, dead_bot));
}
