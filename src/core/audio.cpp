#include "audio.h"
#include "settings.h"

#include <QHash>
#include <QList>
#include <QUrl>
#include <QFileInfo>
#include <QSoundEffect>
#include <QMediaPlayer>
#include <QMediaPlaylist>

// Native Qt Multimedia backend (replaces the bundled Windows/x86 FMOD Ex, which
// has no arm64 macOS build). QSoundEffect gives low-latency playback for the
// classic .wav voices; a small QMediaPlayer pool covers .mp3 effects, and a
// dedicated looping QMediaPlayer drives the background music.

static QHash<QString, QSoundEffect *> EffectCache;   // .wav effects, keyed by path
static QList<QMediaPlayer *> MediaPool;              // round-robin for .mp3 effects
static int MediaPoolCursor = 0;
static const int MediaPoolSize = 8;
static QMediaPlayer *BGMPlayer = NULL;
static QMediaPlaylist *BGMPlaylist = NULL;

void Audio::init() {
    // Players are created lazily on first use; nothing to set up eagerly.
}

void Audio::quit() {
    foreach (QSoundEffect *effect, EffectCache.values())
        effect->deleteLater();
    EffectCache.clear();

    foreach (QMediaPlayer *player, MediaPool)
        player->deleteLater();
    MediaPool.clear();
    MediaPoolCursor = 0;

    stopBGM();
    if (BGMPlayer) {
        BGMPlayer->deleteLater();
        BGMPlayer = NULL;
    }
    if (BGMPlaylist) {
        BGMPlaylist->deleteLater();
        BGMPlaylist = NULL;
    }
}

static void playWithMediaPlayer(const QString &filename) {
    if (MediaPool.size() < MediaPoolSize) {
        QMediaPlayer *player = new QMediaPlayer;
        MediaPool << player;
    }
    QMediaPlayer *player = MediaPool.at(MediaPoolCursor);
    MediaPoolCursor = (MediaPoolCursor + 1) % MediaPoolSize;

    player->stop();
    player->setMedia(QUrl::fromLocalFile(QFileInfo(filename).absoluteFilePath()));
    player->setVolume(qBound(0, int(Config.EffectVolume * 100), 100));
    player->play();
}

void Audio::play(const QString &filename) {
    if (!QFileInfo::exists(filename))
        return;

    if (filename.endsWith(".wav", Qt::CaseInsensitive)) {
        QSoundEffect *effect = EffectCache.value(filename, NULL);
        if (effect == NULL) {
            effect = new QSoundEffect;
            effect->setSource(QUrl::fromLocalFile(QFileInfo(filename).absoluteFilePath()));
            EffectCache.insert(filename, effect);
        } else if (effect->isPlaying()) {
            return;
        }
        effect->setVolume(qBound(0.0, double(Config.EffectVolume), 1.0));
        effect->play();
    } else {
        playWithMediaPlayer(filename);
    }
}

void Audio::stop() {
    foreach (QSoundEffect *effect, EffectCache.values())
        effect->stop();
    foreach (QMediaPlayer *player, MediaPool)
        player->stop();
    stopBGM();
}

void Audio::playBGM(const QString &filename) {
    if (!QFileInfo::exists(filename))
        return;

    if (BGMPlayer == NULL) {
        BGMPlayer = new QMediaPlayer;
        BGMPlaylist = new QMediaPlaylist;
        BGMPlaylist->setPlaybackMode(QMediaPlaylist::Loop);
        BGMPlayer->setPlaylist(BGMPlaylist);
    }

    BGMPlaylist->clear();
    BGMPlaylist->addMedia(QUrl::fromLocalFile(QFileInfo(filename).absoluteFilePath()));
    BGMPlayer->setVolume(qBound(0, int(Config.BGMVolume * 100), 100));
    BGMPlaylist->setCurrentIndex(0);
    BGMPlayer->play();
}

void Audio::setBGMVolume(float volume) {
    if (BGMPlayer)
        BGMPlayer->setVolume(qBound(0, int(volume * 100), 100));
}

void Audio::stopBGM() {
    if (BGMPlayer)
        BGMPlayer->stop();
}

QString Audio::getVersion() {
    return "Qt Multimedia";
}
