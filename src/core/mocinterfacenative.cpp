/* ========================================================================
*    Copyright (C) 2013-2025 Blaze <blaze@vivaldi.net>
*
*    This file is part of eXo.
*
*    eXo is free software: you can redistribute it and/or modify
*    it under the terms of the GNU General Public License as published by
*    the Free Software Foundation, either version 3 of the License, or
*    (at your option) any later version.
*
*    eXo is distributed in the hope that it will be useful,
*    but WITHOUT ANY WARRANTY; without even the implied warranty of
*    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
*    GNU General Public License for more details.
*
*    You should have received a copy of the GNU General Public License
*    along with eXo.  If not, see <http://www.gnu.org/licenses/>.
* ======================================================================== */

#include <QDataStream>
#include <QDir>
#include <QLocalSocket>
#include <QProcess>
#include <QStringList>
#include <QTime>
#include <QVector>

#include <ctime>

#include "socket/protocol.h"
#include "sysutils.h"
#include "mocinterfacenative.h"

#define PLAYER_EXECUTABLE "mocp"

constexpr int MOCN_ERROR = -1;
constexpr int TAGS_COMMENTS = 0x01;
constexpr int TAGS_TIME = 0x02;
constexpr int SOCKET_TIMEOUT = 5000;
constexpr int MAX_STRING_LENGTH = 65536;


struct TagInfo
{
    bool success = false;
    int number = 0;
    int time  = -1;
    int filled = 0;
    QString artist;
    QString title;
    QString album;
};

namespace {

bool readExact(QLocalSocket& socket, char* data, qint64 size) {
    qint64 offset = 0;
    while(offset < size) {
        if(socket.bytesAvailable() == 0) {
            if(socket.state() != QLocalSocket::ConnectedState
                    || !socket.waitForReadyRead(SOCKET_TIMEOUT)) {
                return false;
            }
            continue;
        }
        const qint64 bytesRead = socket.read(
                    data + offset,
                    qMin<qint64>(size - offset, socket.bytesAvailable()));
        if(bytesRead < 0) {
            return false;
        }
        if(bytesRead == 0) {
            if(!socket.waitForReadyRead(SOCKET_TIMEOUT)) {
                return false;
            }
            continue;
        }
        offset += bytesRead;
    }
    return true;
}

bool readIntValue(QLocalSocket& socket, int& value) {
    char data[sizeof(qint32)];
    if(!readExact(socket, data, sizeof(data))) {
        return false;
    }
    QByteArray buffer(data, sizeof(data));
    QDataStream stream(buffer);
    stream.setByteOrder(QDataStream::LittleEndian);
    stream >> value;
    return stream.status() == QDataStream::Ok;
}

bool readStringValue(QLocalSocket& socket, QString& value) {
    int length = 0;
    if(!readIntValue(socket, length)
            || length < 0 || length > MAX_STRING_LENGTH) {
        return false;
    }
    QByteArray buffer(length, '\0');
    if(length > 0 && !readExact(socket, buffer.data(), length)) {
        return false;
    }
    value = QString::fromLocal8Bit(buffer);
    return true;
}

bool readTags(QLocalSocket& socket, TagInfo* tagInfo) {
    QString title, artist, album;
    int number = -1, time = -1, filled = 0;
    if(!readStringValue(socket, title)
            || !readStringValue(socket, artist)
            || !readStringValue(socket, album)
            || !readIntValue(socket, number)
            || !readIntValue(socket, time)
            || !readIntValue(socket, filled)) {
        return false;
    }
    if(tagInfo) {
        tagInfo->title = std::move(title);
        tagInfo->artist = std::move(artist);
        tagInfo->album = std::move(album);
        tagInfo->number = number;
        tagInfo->time = time;
        tagInfo->filled = filled;
        tagInfo->success = true;
    }
    return true;
}

bool skipBytes(QLocalSocket& socket, qint64 size) {
    char buffer[64];
    while(size > 0) {
        const qint64 chunk = qMin<qint64>(size, sizeof(buffer));
        if(!readExact(socket, buffer, chunk)) {
            return false;
        }
        size -= chunk;
    }
    return true;
}

bool skipItem(QLocalSocket& socket) {
    QString ignored;
    return readStringValue(socket, ignored)   // file
            && readStringValue(socket, ignored) // title_tags
            && readTags(socket, nullptr)
            && skipBytes(socket, sizeof(time_t)); // mtime
}

bool skipEventPayload(QLocalSocket& socket, int event) {
    QString ignored;
    switch(event) {
    case EV_PLIST_DEL:
    case EV_QUEUE_DEL:
    case EV_SRV_ERROR:
    case EV_STATUS_MSG:
        return readStringValue(socket, ignored);
    case EV_PLIST_ADD:
    case EV_QUEUE_ADD:
        return skipItem(socket);
    case EV_FILE_TAGS:
        return readStringValue(socket, ignored) && readTags(socket, nullptr);
    case EV_PLIST_MOVE:
    case EV_QUEUE_MOVE:
        return readStringValue(socket, ignored)
                && readStringValue(socket, ignored);
    case EV_STATE:
    case EV_CTIME:
    case EV_BUSY:
    case EV_BITRATE:
    case EV_RATE:
    case EV_CHANNELS:
    case EV_EXIT:
    case EV_PONG:
    case EV_OPTIONS:
    case EV_SEND_PLIST:
    case EV_TAGS:
    case EV_MIXER_CHANGE:
    case EV_AVG_BITRATE:
    case EV_AUDIO_START:
    case EV_AUDIO_STOP:
    case EV_PLIST_CLEAR:
    case EV_QUEUE_CLEAR:
        return true;
    default:
        return false;
    }
}

} // namespace


MocInterfaceNative::MocInterfaceNative(QObject* parent) : PlayerInterface(parent),
    player(QStringLiteral(PLAYER_EXECUTABLE))
{
    if(SysUtils::findProcessId(player) < 0)  // check if player is running
        QProcess::startDetached(player, QStringList{QStringLiteral("-S")});
    startTimer(1000);
}

bool MocInterfaceNative::tryConnectToServer(QLocalSocket& socket) {
    QString path(QDir::homePath() + QStringLiteral("/.moc/socket2"));
    socket.connectToServer(path);
    if(socket.waitForConnected(500)) {
        return true;
    }
    return false;
}

void MocInterfaceNative::writeInt(QLocalSocket& socket, int data) {
    QByteArray buf;
    buf.reserve(sizeof(data));
    QDataStream write(&buf, QIODevice::WriteOnly);
    write.setByteOrder(QDataStream::LittleEndian);
    write << data;
    socket.write(buf);
    socket.waitForBytesWritten();
}

void MocInterfaceNative::writeString(QLocalSocket& socket, const QString& string) {
    QByteArray data(string.toLocal8Bit());
    writeInt(socket, data.size());
    socket.write(data);
    socket.waitForBytesWritten();
}

bool MocInterfaceNative::readPingResponse(QLocalSocket& socket) {
    int event;
    while(readIntValue(socket, event)) {
        if(event == EV_PONG) {
            return true;
        }
        if(event == EV_BUSY || event == EV_EXIT
                || !skipEventPayload(socket, event)) {
            return false;
        }
    }
    return false;
}

int MocInterfaceNative::readIntResponse(QLocalSocket& socket) {
    int event;
    while(readIntValue(socket, event)) {
        if(event == EV_DATA) {
            int value;
            return readIntValue(socket, value) ? value : MOCN_ERROR;
        }
        if(event == EV_BUSY || event == EV_EXIT
                || !skipEventPayload(socket, event)) {
            return MOCN_ERROR;
        }
    }
    return MOCN_ERROR;
}

QString MocInterfaceNative::readStringResponse(QLocalSocket& socket) {
    int event;
    while(readIntValue(socket, event)) {
        if(event == EV_DATA) {
            QString value;
            return readStringValue(socket, value) ? value : QString();
        }
        if(event == EV_BUSY || event == EV_EXIT
                || !skipEventPayload(socket, event)) {
            return QString();
        }
    }
    return QString();
}

bool MocInterfaceNative::readTagInfo(QLocalSocket& socket, TagInfo& tagInfo) {
    return readTags(socket, &tagInfo);
}

TagInfo MocInterfaceNative::readTagResponse(QLocalSocket& socket) {
    TagInfo data;
    int event;
    while(readIntValue(socket, event)) {
        if(event == EV_DATA) {
            readTagInfo(socket, data);
            return data;
        }
        if(event == EV_BUSY || event == EV_EXIT
                || !skipEventPayload(socket, event)) {
            return TagInfo();
        }
    }
    return TagInfo();
}

TagInfo MocInterfaceNative::readFileTagResponse(QLocalSocket& socket, const QString& file) {
    TagInfo data;
    int event;
    while(readIntValue(socket, event)) {
        if(event == EV_FILE_TAGS) {
            QString tagFile;
            if(!readStringValue(socket, tagFile)) {
                return TagInfo();
            }
            if(tagFile == file) {
                readTagInfo(socket, data);
                return data;
            }
            if(!readTags(socket, nullptr)) {
                return TagInfo();
            }
            continue;
        }
        if(event == EV_BUSY || event == EV_EXIT
                || !skipEventPayload(socket, event)) {
            return TagInfo();
        }
    }
    return TagInfo();
}

bool MocInterfaceNative::sendPingCommand(QLocalSocket& socket) {
    writeInt(socket, CMD_PING);
    return readPingResponse(socket);
}

void MocInterfaceNative::sendCommand(QLocalSocket& socket, int command) {
    writeInt(socket, command);
}

void MocInterfaceNative::sendCommandParam(QLocalSocket& socket, int command, int param) {
    writeInt(socket, command);
    writeInt(socket, param);
}

void MocInterfaceNative::sendCommandParam(QLocalSocket& socket, int command, const QString& param) {
    writeInt(socket, command);
    writeString(socket, param);
}

int MocInterfaceNative::sendIntCommand(QLocalSocket& socket, int command) {
    writeInt(socket, command);
    return readIntResponse(socket);
}

QString MocInterfaceNative::sendStringCommand(QLocalSocket& socket, int command) {
    writeInt(socket, command);
    return readStringResponse(socket);
}

TagInfo MocInterfaceNative::sendTagCommand(QLocalSocket& socket) {
    writeInt(socket, CMD_GET_TAGS);
    return readTagResponse(socket);
}

TagInfo MocInterfaceNative::sendFileTagCommand(QLocalSocket& socket, const QString& file) {
    writeInt(socket, CMD_GET_FILE_TAGS);
    writeString(socket, file);
    writeInt(socket, TAGS_COMMENTS | TAGS_TIME);
    return readFileTagResponse(socket, file);
}

void MocInterfaceNative::runServer() {
    if(SysUtils::findProcessId(player) < 0) {  // check if player is running
        QProcess p;
        p.start(player, QStringList{QStringLiteral("-S")}, QIODevice::NotOpen);
        p.waitForFinished();
    }
}

PState MocInterfaceNative::updateInfo() {
    QLocalSocket socket;
    if(!tryConnectToServer(socket)) {
        state = PState::Offline;
        track.caption.clear();
        return state;
    }
    if(!sendPingCommand(socket)) {
        socket.disconnectFromServer();
        return state;
    }

    int receivedState = sendIntCommand(socket, CMD_GET_STATE);
    if(receivedState == STATE_STOP) {
        state = PState::Stop;
        track.caption.clear();
        socket.disconnectFromServer();
        return state;
    }
    else if(receivedState == STATE_PLAY)
        state = PState::Play;
    else if(receivedState == STATE_PAUSE)
        state = PState::Pause;
    else {
        socket.disconnectFromServer();
        return state;
    }

    const int ctime = sendIntCommand(socket, CMD_GET_CTIME);
    const QString file = sendStringCommand(socket, CMD_GET_SNAME);
    if(!file.isEmpty()) {
        track.isStream = file.startsWith("http") || file.startsWith("ftp");
        track.file = std::move(file);
    }
    const TagInfo tagInfo = file.isEmpty()
                                ? TagInfo() : track.isStream
                                      ? sendTagCommand(socket) : sendFileTagCommand(socket, file);
    socket.disconnectFromServer();

    if(ctime > 0) {
        track.currSec = ctime;
    }
    int trackNumber = 0;
    if(tagInfo.success) {
        if(tagInfo.title.isEmpty() && track.isStream) {
            return state;  // workaround for unreliable tag reading
        }
        track.title = std::move(tagInfo.title);
        track.artist = std::move(tagInfo.artist);
        track.album = std::move(tagInfo.album);
        trackNumber = tagInfo.number;
        static int totalSec = 10*60;
        if(tagInfo.filled & TAGS_TIME && tagInfo.time > 0) {
            totalSec = tagInfo.time;
        }
        track.totalSec = totalSec;
    } else {
        return state;
    }

    track.caption = track.isStream
                        ? track.title
                        : QString("%1 %2 - %3 (%4)").arg(
                              QString::number(trackNumber),
                              track.artist,
                              track.title,
                              track.album);
    track.totalTime = QTime(0, 0, 0).addSecs(track.totalSec).toString("mm:ss");

    if(track.isStream) {
        track.totalSec = 10*60;
        const QString dash = QStringLiteral(" - ");
        if(track.caption.contains(dash)) {
            track.artist = track.caption.section(dash, 0, 0);
            track.title = track.caption.section(dash, 1, -1);
        }
    }
    return state;
}

const QString MocInterfaceNative::id() const {
    return QStringLiteral("music on console");
}

#define SEND_COMMAND(__method, __option)\
void MocInterfaceNative::__method() {\
        QLocalSocket socket;\
        tryConnectToServer(socket);\
        sendCommand(socket, __option);\
        socket.disconnectFromServer();\
}

SEND_COMMAND(quit, CMD_QUIT)

#define SEND_COMMAND_PARAM(__method, __option)\
void MocInterfaceNative::__method(int param) {\
        QLocalSocket socket;\
        tryConnectToServer(socket);\
        sendCommandParam(socket, __option, param);\
        socket.disconnectFromServer();\
}

SEND_COMMAND_PARAM(jump, CMD_JUMP_TO)
SEND_COMMAND_PARAM(seek, CMD_SEEK)
SEND_COMMAND_PARAM(volume, CMD_SET_MIXER)

#define SEND_COMMAND_PARAM_EMPTY(__method, __option, __final)\
void MocInterfaceNative::__method() {\
        QLocalSocket socket;\
        tryConnectToServer(socket);\
        sendCommandParam(socket, __option, __final);\
        socket.disconnectFromServer();\
}

SEND_COMMAND_PARAM_EMPTY(stop, CMD_STOP, CMD_DISCONNECT)
SEND_COMMAND_PARAM_EMPTY(pause, CMD_PAUSE, CMD_DISCONNECT)
SEND_COMMAND_PARAM_EMPTY(prev, CMD_PREV, CMD_DISCONNECT)
SEND_COMMAND_PARAM_EMPTY(next, CMD_NEXT, CMD_DISCONNECT)

void MocInterfaceNative::playPause() {
    QLocalSocket socket;
    tryConnectToServer(socket);
    int result = sendIntCommand(socket, CMD_GET_STATE);
    if(result == STATE_PAUSE) {
        sendCommandParam(socket, CMD_UNPAUSE, CMD_DISCONNECT);
    }
    else if (result == STATE_PLAY) {
        sendCommandParam(socket, CMD_PAUSE, CMD_DISCONNECT);
    }
    socket.disconnectFromServer();
}

void MocInterfaceNative::changeVolume(int diff) {
    QLocalSocket socket;
    tryConnectToServer(socket);
    int result = sendIntCommand(socket, CMD_GET_MIXER);
    result += diff;
    qBound(0, result, 100);
    sendCommandParam(socket, CMD_SET_MIXER, result);
    socket.disconnectFromServer();
}

void MocInterfaceNative::showPlayer() {
    const QVector<QString> apps = SysUtils::findFullPaths(
        SysUtils::terminalApps);
    const QString term = apps.isEmpty() ? QStringLiteral("xterm") : apps.at(0);
    QProcess::startDetached(
        term,
        QStringList{QStringLiteral("-e"),
                    QStringLiteral(PLAYER_EXECUTABLE)});
}

static QString resolveFilePath(const QString& file) {
    if(file.contains(QLatin1String("://"))) {
        return file;
    }
    return QDir::current().absoluteFilePath(file);
}

void MocInterfaceNative::play() {
    QLocalSocket socket;
    tryConnectToServer(socket);
    sendCommandParam(socket, CMD_PLAY, QString());
    socket.disconnectFromServer();
}

void MocInterfaceNative::openUri(const QString& file) {
    runServer();
    QLocalSocket socket;
    tryConnectToServer(socket);
    sendCommand(socket, CMD_LIST_CLEAR);
    sendCommandParam(socket, CMD_LIST_ADD, resolveFilePath(file));
    sendCommandParam(socket, CMD_PLAY, QString());
    socket.disconnectFromServer();
}

void MocInterfaceNative::appendFile(const QStringList& files) {
    runServer();
    QLocalSocket socket;
    tryConnectToServer(socket);
    for(const QString& file : files) {
        sendCommandParam(socket, CMD_LIST_ADD, resolveFilePath(file));
    }
    socket.disconnectFromServer();
}

void MocInterfaceNative::clearPlaylist() {
    QLocalSocket socket;
    tryConnectToServer(socket);
    sendCommand(socket, CMD_LIST_CLEAR);
    socket.disconnectFromServer();
}

void MocInterfaceNative::timerEvent(QTimerEvent* event) {
    Q_UNUSED(event);
    notify();
}

void MocInterfaceNative::shutdown() {
    // nothing to shutdown as far as we are not triggering QProcess periodically
}
