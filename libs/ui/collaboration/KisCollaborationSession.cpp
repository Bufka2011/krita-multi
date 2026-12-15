/*
 *  SPDX-FileCopyrightText: 2026 Krita Developers
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisCollaborationSession.h"

#include <QDataStream>
#include <QHash>
#include <QMutex>
#include <QMutexLocker>
#include <QSet>
#include <QMap>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>

#include <klocalizedstring.h>
#include <kundo2stack.h>

#include <kis_image.h>
#include <kis_signal_compressor.h>

#include "KisDocument.h"
#include "KisPart.h"

#include "KisCollaborationConnection.h"
#include "KisCollaborationProtocol.h"
#include "KisCollaborationSynchronizer.h"
#include "KisCollaborationUndoStore.h"
#include "KisCollaborationUpdate.h"
#include "KisCollaborationUtils.h"

using namespace KisCollaborationProtocol;

namespace {

const quint32 HostPeerId = 0;

struct IncomingUpdate {
    quint32 authorId;
    quint32 sequence;
    KisCollaborationUpdate update;
};

struct QueuedChange {
    KisCollaborationChange change;
    KisCollaborationActionDataSP action;
};

QColor peerColor(quint32 peerId)
{
    static const QVector<QColor> colors = {
        QColor(0xe0, 0x40, 0x40), QColor(0x30, 0x90, 0xe0), QColor(0x40, 0xb0, 0x40),
        QColor(0xe0, 0x90, 0x20), QColor(0xa0, 0x50, 0xd0), QColor(0x20, 0xb0, 0xb0),
        QColor(0xd0, 0x50, 0x90), QColor(0x80, 0x80, 0x30)
    };
    return colors[peerId % colors.size()];
}

template <typename... Arguments>
QByteArray createMessage(MessageType type, const Arguments &... arguments)
{
    QByteArray message;
    QDataStream stream(&message, QIODevice::WriteOnly);
    stream.setVersion(StreamVersion);
    stream << quint8(type);
    (stream << ... << arguments);
    return message;
}

QByteArray serializePeers(const QList<KisCollaborationSession::Peer> &peers)
{
    QByteArray data;
    QDataStream stream(&data, QIODevice::WriteOnly);
    stream.setVersion(StreamVersion);

    stream << quint32(peers.size());
    Q_FOREACH (const KisCollaborationSession::Peer &peer, peers) {
        stream << peer.id << peer.name << peer.color << peer.cursorVisible << peer.cursorPosition;
    }
    return data;
}

bool deserializePeers(const QByteArray &data, QList<KisCollaborationSession::Peer> *peers)
{
    QDataStream stream(data);
    stream.setVersion(StreamVersion);

    quint32 count = 0;
    stream >> count;

    for (quint32 i = 0; i < count && stream.status() == QDataStream::Ok; i++) {
        KisCollaborationSession::Peer peer;
        stream >> peer.id >> peer.name >> peer.color >> peer.cursorVisible >> peer.cursorPosition;
        peers->append(peer);
    }
    return stream.status() == QDataStream::Ok;
}

}

struct KisCollaborationSession::Private
{
    Private(KisCollaborationSession *q)
        : synchronizeCompressor(50, KisSignalCompressor::FIRST_INACTIVE, q)
        , cursorCompressor(50, KisSignalCompressor::FIRST_ACTIVE, q)
    {
    }

    QString userName;
    quint32 localId {HostPeerId};
    bool isHost {false};
    bool isActive {false};
    QString password;

    QPointer<KisDocument> document;
    QSharedPointer<KisCollaborationSynchronizer> synchronizer;
    bool synchronizedStateIsReady {false};
    bool isSynchronizing {false};

    /**
     * The changes captured in the threads of the strokes, they are sent from
     * the GUI thread, and the actions whose changes are not captured yet
     */
    QMutex queueMutex;
    QList<QueuedChange> queuedChanges;
    QList<KisCollaborationActionDataSP> awaitingActions;

    bool undoStackChanged {false};
    int lastUndoIndex {0};
    QString actionName;

    QMap<quint32, Peer> peers;
    QList<IncomingUpdate> incomingUpdates;

    // host
    QTcpServer *server {nullptr};
    QHash<KisCollaborationConnection*, quint32> clientIds;
    QSet<quint32> welcomedPeers;
    QList<quint32> joiningPeers;
    quint32 nextPeerId {HostPeerId + 1};

    // client
    KisCollaborationConnection *hostConnection {nullptr};
    quint32 nextSequence {1};

    /// the connections are closed, the session ends after applying the received updates
    bool isEnding {false};
    QString endReason;

    KisSignalCompressor synchronizeCompressor;
    KisSignalCompressor cursorCompressor;
    QPointF cursorPosition;
    bool cursorVisible {false};

    KisCollaborationConnection *connectionForPeer(quint32 peerId) const {
        return clientIds.key(peerId, nullptr);
    }

    QString peerName(quint32 peerId) const {
        return peers.contains(peerId) ? peers[peerId].name : i18n("Unknown user");
    }
};

KisCollaborationSession::KisCollaborationSession(const QString &userName, QObject *parent)
    : QObject(parent)
    , m_d(new Private(this))
{
    m_d->userName = userName;

    /**
     * Saving a node for the others runs a nested event loop, so the
     * synchronization never runs inside the compressor itself
     */
    connect(&m_d->synchronizeCompressor, SIGNAL(timeout()), SLOT(slotSynchronize()), Qt::QueuedConnection);
    connect(&m_d->cursorCompressor, SIGNAL(timeout()), SLOT(slotSendCursor()));
}

KisCollaborationSession::~KisCollaborationSession()
{
}

bool KisCollaborationSession::startHosting(KisDocument *document, quint16 port, const QString &password, QString *errorMessage)
{
    KIS_SAFE_ASSERT_RECOVER_RETURN_VALUE(!m_d->isActive && document, false);

    m_d->server = new QTcpServer(this);
    if (!m_d->server->listen(QHostAddress::Any, port)) {
        if (errorMessage) {
            *errorMessage = m_d->server->errorString();
        }
        delete m_d->server;
        m_d->server = nullptr;
        return false;
    }

    connect(m_d->server, SIGNAL(newConnection()), SLOT(slotNewConnection()));

    m_d->isHost = true;
    m_d->localId = HostPeerId;
    m_d->password = password;

    m_d->document = document;
    m_d->synchronizer.reset(new KisCollaborationSynchronizer(document), &QObject::deleteLater);
    setParent(document);

    /**
     * The older commands cannot be undone once the others change the image,
     * see KisCollaborationActionCommand
     */
    document->undoStack()->clear();
    installUndoStore();

    connect(document, SIGNAL(destroyed(QObject*)), SLOT(slotDocumentDestroyed()));
    connect(document->undoStack(), SIGNAL(indexChanged(int)), SLOT(slotUndoIndexChanged(int)));
    connect(document->image().data(), SIGNAL(sigImageUpdated(QRect)), SLOT(slotRequestSynchronization()));
    connect(document, SIGNAL(sigGuidesConfigChanged(KisGuidesConfig)), SLOT(slotRequestSynchronization()));
    m_d->lastUndoIndex = document->undoStack()->index();

    m_d->isActive = true;
    slotRequestSynchronization();

    return true;
}

void KisCollaborationSession::join(const QString &address, quint16 port, const QString &password)
{
    KIS_SAFE_ASSERT_RECOVER_RETURN(!m_d->isActive && !m_d->hostConnection);

    m_d->isHost = false;
    m_d->password = password;

    QTcpSocket *socket = new QTcpSocket();
    m_d->hostConnection = new KisCollaborationConnection(socket, this);

    connect(m_d->hostConnection, SIGNAL(sigMessageReceived(QByteArray)), SLOT(slotMessageReceived(QByteArray)));
    connect(m_d->hostConnection, SIGNAL(sigDisconnected(QString)), SLOT(slotConnectionClosed(QString)));

    socket->connectToHost(address, port);

    // the socket keeps the message until the connection is established
    m_d->hostConnection->sendMessage(createMessage(Hello, Version, m_d->userName, m_d->password));
}

void KisCollaborationSession::leave()
{
    closeConnections();
    m_d->endReason = QString();
    endWhenReceivedUpdatesApplied();
}

void KisCollaborationSession::closeConnections()
{
    if (m_d->server) {
        m_d->server->close();
    }

    Q_FOREACH (KisCollaborationConnection *connection, m_d->clientIds.keys()) {
        connection->disconnect(this);
        connection->close();
        connection->deleteLater();
    }
    m_d->clientIds.clear();
    m_d->welcomedPeers.clear();
    m_d->joiningPeers.clear();

    if (m_d->hostConnection) {
        m_d->hostConnection->disconnect(this);
        m_d->hostConnection->close();
        m_d->hostConnection->deleteLater();
        m_d->hostConnection = nullptr;
    }
}

void KisCollaborationSession::endWhenReceivedUpdatesApplied()
{
    /**
     * The updates received before the connections were closed are still
     * applied. If the image is busy, it happens later, see slotSynchronize().
     */
    m_d->isEnding = true;
    if (!m_d->document || m_d->incomingUpdates.isEmpty() || synchronize()) {
        endSession();
    }
}

KisCollaborationSession *KisCollaborationSession::sessionForDocument(KisDocument *document)
{
    if (!document) return nullptr;

    Q_FOREACH (KisCollaborationSession *session, document->findChildren<KisCollaborationSession*>(QString(), Qt::FindDirectChildrenOnly)) {
        if (session->isActive()) {
            return session;
        }
    }
    return nullptr;
}

bool KisCollaborationSession::isHost() const
{
    return m_d->isHost;
}

bool KisCollaborationSession::isActive() const
{
    return m_d->isActive;
}

KisDocument *KisCollaborationSession::document() const
{
    return m_d->document;
}

QString KisCollaborationSession::userName() const
{
    return m_d->userName;
}

quint16 KisCollaborationSession::port() const
{
    return m_d->server ? m_d->server->serverPort() : 0;
}

QList<KisCollaborationSession::Peer> KisCollaborationSession::peers() const
{
    QList<Peer> result;
    Q_FOREACH (const Peer &peer, m_d->peers) {
        if (peer.id != m_d->localId) {
            result.append(peer);
        }
    }
    return result;
}

void KisCollaborationSession::setCursor(const QPointF &position, bool visible)
{
    if (m_d->cursorPosition == position && m_d->cursorVisible == visible) return;

    m_d->cursorPosition = position;
    m_d->cursorVisible = visible;
    m_d->cursorCompressor.start();
}

void KisCollaborationSession::slotSendCursor()
{
    if (!m_d->isActive) return;

    const QByteArray message = createMessage(Cursor, m_d->localId, m_d->cursorVisible, m_d->cursorPosition);

    if (m_d->isHost) {
        Q_FOREACH (quint32 peerId, m_d->welcomedPeers) {
            m_d->connectionForPeer(peerId)->sendMessage(message);
        }
    } else if (m_d->hostConnection) {
        m_d->hostConnection->sendMessage(message);
    }
}

void KisCollaborationSession::slotNewConnection()
{
    while (m_d->server->hasPendingConnections()) {
        QTcpSocket *socket = m_d->server->nextPendingConnection();
        KisCollaborationConnection *connection = new KisCollaborationConnection(socket, this);

        connect(connection, SIGNAL(sigMessageReceived(QByteArray)), SLOT(slotMessageReceived(QByteArray)));
        connect(connection, SIGNAL(sigDisconnected(QString)), SLOT(slotConnectionClosed(QString)));

        // the peer gets its id after sending a valid greeting
        m_d->clientIds.insert(connection, 0);
    }
}

void KisCollaborationSession::slotMessageReceived(const QByteArray &message)
{
    KisCollaborationConnection *connection = qobject_cast<KisCollaborationConnection*>(sender());
    KIS_SAFE_ASSERT_RECOVER_RETURN(connection);

    QDataStream stream(message);
    stream.setVersion(StreamVersion);

    quint8 type = 0;
    stream >> type;

    if (m_d->isHost) {
        const quint32 peerId = m_d->clientIds.value(connection, 0);

        if (type == Hello && peerId == 0) {
            quint32 version = 0;
            QString name;
            QString password;
            stream >> version >> name >> password;

            QString rejectReason;
            if (stream.status() != QDataStream::Ok || version != Version) {
                rejectReason = i18n("The host uses a different version of Krita Net.");
            } else if (password != m_d->password) {
                rejectReason = i18n("Wrong password.");
            }

            if (!rejectReason.isEmpty()) {
                connection->sendMessage(createMessage(Reject, rejectReason));
                connection->close();
                return;
            }

            Peer peer;
            peer.id = m_d->nextPeerId++;
            peer.name = name.isEmpty() ? i18n("User %1", peer.id) : name;
            peer.color = peerColor(peer.id);

            m_d->clientIds[connection] = peer.id;
            m_d->peers.insert(peer.id, peer);
            m_d->joiningPeers.append(peer.id);

            slotRequestSynchronization();

        } else if (type == Update && m_d->welcomedPeers.contains(peerId)) {
            quint32 sequence = 0;
            QByteArray data;
            stream >> sequence >> data;

            IncomingUpdate incoming;
            incoming.authorId = peerId;
            incoming.sequence = sequence;

            if (stream.status() != QDataStream::Ok ||
                !KisCollaborationUpdate::deserialize(data, &incoming.update)) {

                qWarning() << "KisCollaborationSession: received a broken update from" << connection->peerAddress();
                connection->close();
                return;
            }

            m_d->incomingUpdates.append(incoming);
            slotRequestSynchronization();

        } else if (type == Cursor && m_d->welcomedPeers.contains(peerId)) {
            quint32 unusedId = 0;
            bool visible = false;
            QPointF position;
            stream >> unusedId >> visible >> position;

            m_d->peers[peerId].cursorVisible = visible;
            m_d->peers[peerId].cursorPosition = position;
            Q_EMIT sigCursorsChanged();

            const QByteArray relayed = createMessage(Cursor, peerId, visible, position);

            Q_FOREACH (quint32 otherId, m_d->welcomedPeers) {
                if (otherId != peerId) {
                    m_d->connectionForPeer(otherId)->sendMessage(relayed);
                }
            }
        }

        return;
    }

    if (type == Welcome && !m_d->isActive) {
        quint32 localId = 0;
        QByteArray documentData;
        QByteArray peersData;
        stream >> localId >> documentData >> peersData;

        QList<Peer> peers;
        KisDocument *document = KisPart::instance()->createDocument();

        if (stream.status() != QDataStream::Ok ||
            !deserializePeers(peersData, &peers) ||
            !KisCollaborationUtils::loadDocument(document, documentData)) {

            delete document;
            slotConnectionClosed(i18n("Could not load the shared document."));
            return;
        }

        Q_FOREACH (const Peer &peer, peers) {
            m_d->peers.insert(peer.id, peer);
        }

        m_d->localId = localId;
        m_d->document = document;
        m_d->synchronizer.reset(new KisCollaborationSynchronizer(document), &QObject::deleteLater);
        setParent(document);
        installUndoStore();

        /**
         * The synchronized state is the state of the received document. It
         * should be ready before the user makes any change, otherwise the
         * change would be taken for a part of the shared document.
         */
        document->image()->barrierLock(true);
        m_d->synchronizer->resetSynchronizedState();
        document->image()->unlock();
        m_d->synchronizedStateIsReady = true;

        connect(document, SIGNAL(destroyed(QObject*)), SLOT(slotDocumentDestroyed()));
        connect(document->undoStack(), SIGNAL(indexChanged(int)), SLOT(slotUndoIndexChanged(int)));
        connect(document->image().data(), SIGNAL(sigImageUpdated(QRect)), SLOT(slotRequestSynchronization()));
        connect(document, SIGNAL(sigGuidesConfigChanged(KisGuidesConfig)), SLOT(slotRequestSynchronization()));
        m_d->lastUndoIndex = document->undoStack()->index();

        m_d->isActive = true;
        slotRequestSynchronization();

        Q_EMIT sigDocumentReceived(document);
        Q_EMIT sigPeersChanged();
        Q_EMIT sigCursorsChanged();

    } else if (type == Reject) {
        QString reason;
        stream >> reason;
        slotConnectionClosed(reason);

    } else if (type == PeerJoined) {
        Peer peer;
        stream >> peer.id >> peer.name >> peer.color;
        m_d->peers.insert(peer.id, peer);
        Q_EMIT sigPeersChanged();

    } else if (type == PeerLeft) {
        quint32 peerId = 0;
        stream >> peerId;
        m_d->peers.remove(peerId);
        Q_EMIT sigPeersChanged();
        Q_EMIT sigCursorsChanged();

    } else if (type == Update && m_d->isActive) {
        IncomingUpdate incoming;
        QByteArray data;
        stream >> incoming.authorId >> incoming.sequence >> data;

        if (stream.status() != QDataStream::Ok ||
            !KisCollaborationUpdate::deserialize(data, &incoming.update)) {

            slotConnectionClosed(i18n("Received broken data from the host."));
            return;
        }

        m_d->incomingUpdates.append(incoming);
        slotRequestSynchronization();

    } else if (type == Cursor && m_d->isActive) {
        quint32 peerId = 0;
        bool visible = false;
        QPointF position;
        stream >> peerId >> visible >> position;

        if (m_d->peers.contains(peerId)) {
            m_d->peers[peerId].cursorVisible = visible;
            m_d->peers[peerId].cursorPosition = position;
            Q_EMIT sigCursorsChanged();
        }
    }
}

void KisCollaborationSession::slotConnectionClosed(const QString &errorString)
{
    KisCollaborationConnection *connection = qobject_cast<KisCollaborationConnection*>(sender());

    if (!m_d->isHost) {
        m_d->endReason = errorString.isEmpty() ?
            i18n("The connection to the host was closed.") : errorString;

        closeConnections();
        endWhenReceivedUpdatesApplied();
        return;
    }

    KIS_SAFE_ASSERT_RECOVER_RETURN(connection);

    const quint32 peerId = m_d->clientIds.take(connection);
    connection->disconnect(this);
    connection->deleteLater();

    if (peerId == 0) return;

    const bool wasWelcomed = m_d->welcomedPeers.remove(peerId);
    m_d->joiningPeers.removeAll(peerId);
    m_d->peers.remove(peerId);

    if (wasWelcomed) {
        const QByteArray message = createMessage(PeerLeft, peerId);

        Q_FOREACH (quint32 otherId, m_d->welcomedPeers) {
            m_d->connectionForPeer(otherId)->sendMessage(message);
        }
    }

    Q_EMIT sigPeersChanged();
    Q_EMIT sigCursorsChanged();
}

void KisCollaborationSession::slotUndoIndexChanged(int index)
{
    // the undo stack is cleared when the document is being destroyed
    if (!m_d->isActive || !m_d->document) return;

    KUndo2Stack *undoStack = m_d->document->undoStack();

    m_d->actionName = index < m_d->lastUndoIndex ?
        i18nc("@info:undo the name of an undone action", "Undo %1", undoStack->text(index)) :
        undoStack->text(index - 1);

    m_d->lastUndoIndex = index;
    m_d->undoStackChanged = true;

    slotRequestSynchronization();
}

void KisCollaborationSession::slotRequestSynchronization()
{
    if (!m_d->isActive) return;

    m_d->synchronizeCompressor.start();
}

void KisCollaborationSession::slotSynchronize()
{
    if (synchronize() && m_d->isEnding) {
        endSession();
    }
}

bool KisCollaborationSession::synchronize()
{
    if (!m_d->isActive || !m_d->document) return true;

    // called from the nested event loop of the running synchronization
    if (m_d->isSynchronizing) {
        m_d->synchronizeCompressor.start();
        return false;
    }

    KisImageSP image = m_d->document->image();
    if (!image->tryBarrierLock()) {
        m_d->synchronizeCompressor.start();
        return false;
    }

    m_d->isSynchronizing = true;
    QStringList failedNodes;

    /**
     * The host takes the synchronized state when the image is idle for the
     * first time. Nobody has joined yet, the users that join receive the
     * whole document.
     */
    if (!m_d->synchronizedStateIsReady) {
        m_d->synchronizer->resetSynchronizedState();
        m_d->synchronizedStateIsReady = true;
        m_d->undoStackChanged = false;

        // the changes made so far are a part of the shared document
        QMutexLocker locker(&m_d->queueMutex);
        Q_FOREACH (KisCollaborationActionDataSP action, m_d->awaitingActions) {
            action->touchesSynchronizedState = true;
        }
        m_d->awaitingActions.clear();
    } else if (!m_d->isEnding) {
        const bool checkContent = m_d->undoStackChanged;
        m_d->undoStackChanged = false;

        captureChangesLocked(KisCollaborationActionDataSP(), checkContent, m_d->actionName);
        failedNodes = m_d->synchronizer->takeFailedNodes();
    }

    while (!m_d->incomingUpdates.isEmpty()) {
        const IncomingUpdate incoming = m_d->incomingUpdates.takeFirst();

        if (!m_d->isHost) {
            if (incoming.authorId == m_d->localId) {
                m_d->synchronizer->confirmPendingUpdates(incoming.sequence);
            }
            m_d->synchronizer->applyUpdate(incoming.update, KisCollaborationSynchronizer::RemoteUpdate);
            continue;
        }

        m_d->synchronizer->applyUpdate(incoming.update, KisCollaborationSynchronizer::RemoteUpdate);

        // the others get the update in the order the host has applied it
        KisCollaborationUpdate relayedUpdate = incoming.update;
        KisCollaborationUpdate confirmation;

        if (incoming.update.hasStructure) {
            m_d->synchronizer->addStructureSnapshot(&relayedUpdate);
            m_d->synchronizer->addStructureSnapshot(&confirmation);
        }

        const QByteArray relayedMessage =
            createMessage(Update, incoming.authorId, incoming.sequence, relayedUpdate.serialize());
        const QByteArray confirmationMessage =
            createMessage(Update, incoming.authorId, incoming.sequence, confirmation.serialize());

        Q_FOREACH (quint32 peerId, m_d->welcomedPeers) {
            m_d->connectionForPeer(peerId)->sendMessage(peerId == incoming.authorId ?
                                                            confirmationMessage :
                                                            relayedMessage);
        }
    }

    image->unlock();

    if (m_d->isHost && !m_d->joiningPeers.isEmpty()) {
        QByteArray documentData = m_d->document->serializeToNativeByteArray();

        if (documentData.isEmpty()) {
            m_d->synchronizeCompressor.start();
        } else {
            welcomeJoiningPeers(documentData);
        }
    }

    m_d->isSynchronizing = false;

    if (!failedNodes.isEmpty()) {
        Q_EMIT sigSynchronizationFailed(i18n("Could not share these layers with the other users: %1",
                                             failedNodes.join(", ")));
    }

    return true;
}

void KisCollaborationSession::captureActionChanges(KisCollaborationActionDataSP action)
{
    if (QThread::currentThread() != thread()) {
        /**
         * A stroke has just finished and adds its command from its own
         * thread. No other stroke can change the image at this moment.
         */
        if (m_d->synchronizedStateIsReady && !m_d->isEnding) {
            QueuedChange queued;
            queued.change = m_d->synchronizer->captureChanges(true);
            queued.action = action;

            QMutexLocker locker(&m_d->queueMutex);
            m_d->queuedChanges.append(queued);
        } else {
            QMutexLocker locker(&m_d->queueMutex);
            m_d->awaitingActions.append(action);
        }

        QMetaObject::invokeMethod(this, "slotRequestSynchronization", Qt::QueuedConnection);
        return;
    }

    KisImageSP image;
    if (m_d->document) {
        image = m_d->document->image();
    }

    if (image && m_d->synchronizedStateIsReady && !m_d->isEnding && !m_d->isSynchronizing &&
        image->tryBarrierLock()) {

        m_d->isSynchronizing = true;
        captureChangesLocked(action, true, m_d->actionName);
        m_d->isSynchronizing = false;

        image->unlock();
        return;
    }

    // the image is busy, the changes are captured with the next synchronization
    {
        QMutexLocker locker(&m_d->queueMutex);
        m_d->awaitingActions.append(action);
    }
    slotRequestSynchronization();
}

void KisCollaborationSession::captureLocalChanges()
{
    if (!m_d->synchronizedStateIsReady || m_d->isEnding || m_d->isSynchronizing) return;

    m_d->isSynchronizing = true;
    captureChangesLocked(KisCollaborationActionDataSP(), true, m_d->actionName);
    m_d->isSynchronizing = false;
}

void KisCollaborationSession::applyLocalUpdates(const QVector<KisCollaborationUpdate> &updates,
                                                const QString &actionName)
{
    const bool canSend = m_d->synchronizedStateIsReady && !m_d->isEnding && !m_d->isSynchronizing;

    if (canSend) {
        m_d->isSynchronizing = true;

        // the changes made before belong to their own actions
        captureChangesLocked(KisCollaborationActionDataSP(), true, m_d->actionName);
    }

    Q_FOREACH (const KisCollaborationUpdate &update, updates) {
        m_d->synchronizer->applyUpdate(update, KisCollaborationSynchronizer::LocalUpdate);
    }

    if (canSend) {
        KisCollaborationChange change = m_d->synchronizer->captureChanges(true);
        handleChange(&change, KisCollaborationActionDataSP(), actionName);

        m_d->isSynchronizing = false;
    }
}

void KisCollaborationSession::captureChangesLocked(KisCollaborationActionDataSP action,
                                                   bool checkContent,
                                                   const QString &actionName)
{
    flushQueuedChanges();

    KisCollaborationChange change = m_d->synchronizer->captureChanges(checkContent);

    QList<KisCollaborationActionDataSP> awaitingActions;
    {
        QMutexLocker locker(&m_d->queueMutex);
        awaitingActions.swap(m_d->awaitingActions);
    }

    /**
     * The changes of the actions added while the image was busy cannot be
     * told apart, they are undone with the last one of them
     */
    if (!action && !awaitingActions.isEmpty()) {
        action = awaitingActions.last();
    }
    Q_FOREACH (KisCollaborationActionDataSP awaitingAction, awaitingActions) {
        awaitingAction->touchesSynchronizedState = true;
    }

    handleChange(&change, action, actionName);
}

void KisCollaborationSession::flushQueuedChanges()
{
    QList<QueuedChange> queuedChanges;
    {
        QMutexLocker locker(&m_d->queueMutex);
        queuedChanges.swap(m_d->queuedChanges);
    }

    for (int i = 0; i < queuedChanges.size(); i++) {
        handleChange(&queuedChanges[i].change, queuedChanges[i].action, m_d->actionName);
    }
}

void KisCollaborationSession::handleChange(KisCollaborationChange *change,
                                           KisCollaborationActionDataSP action,
                                           const QString &actionName)
{
    m_d->synchronizer->saveNodes(change);

    if (action) {
        action->touchesSynchronizedState |= change->touchesSynchronizedState;

        if (!change->forward.isEmpty()) {
            action->forward.append(change->forward);
            action->reverse.append(change->reverse);
        }
    }

    if (!change->forward.isEmpty()) {
        KisCollaborationUpdate update = change->forward;
        update.actionName = actionName;
        sendUpdate(update);
    }
}

void KisCollaborationSession::sendUpdate(const KisCollaborationUpdate &update)
{
    if (m_d->isHost) {
        KisCollaborationUpdate snapshotUpdate = update;
        if (snapshotUpdate.hasStructure) {
            m_d->synchronizer->addStructureSnapshot(&snapshotUpdate);
        }

        const QByteArray message = createMessage(Update, HostPeerId, quint32(0), snapshotUpdate.serialize());

        Q_FOREACH (quint32 peerId, m_d->welcomedPeers) {
            m_d->connectionForPeer(peerId)->sendMessage(message);
        }
    } else if (m_d->hostConnection) {
        const quint32 sequence = m_d->nextSequence++;
        m_d->synchronizer->addPendingUpdate(update, sequence);

        m_d->hostConnection->sendMessage(createMessage(Update, sequence, update.serialize()));
    }
}

void KisCollaborationSession::installUndoStore()
{
    m_d->document->image()->setUndoStore(
        new KisCollaborationUndoStore(m_d->document, m_d->synchronizer, this));
}

void KisCollaborationSession::welcomeJoiningPeers(const QByteArray &documentData)
{
    const QList<quint32> joiningPeers = m_d->joiningPeers;
    m_d->joiningPeers.clear();

    Q_FOREACH (quint32 peerId, joiningPeers) {
        KisCollaborationConnection *connection = m_d->connectionForPeer(peerId);
        if (!connection || !m_d->peers.contains(peerId)) continue;

        QList<Peer> otherPeers;
        Peer host;
        host.id = HostPeerId;
        host.name = m_d->userName;
        host.color = peerColor(HostPeerId);
        host.cursorVisible = m_d->cursorVisible;
        host.cursorPosition = m_d->cursorPosition;
        otherPeers.append(host);

        Q_FOREACH (quint32 otherId, m_d->welcomedPeers) {
            otherPeers.append(m_d->peers[otherId]);
        }

        const QByteArray welcome = createMessage(Welcome, peerId, documentData, serializePeers(otherPeers));

        const Peer &peer = m_d->peers[peerId];
        const QByteArray joined = createMessage(PeerJoined, peer.id, peer.name, peer.color);

        Q_FOREACH (quint32 otherId, m_d->welcomedPeers) {
            m_d->connectionForPeer(otherId)->sendMessage(joined);
        }

        connection->sendMessage(welcome);
        m_d->welcomedPeers.insert(peerId);
    }

    Q_EMIT sigPeersChanged();
}

void KisCollaborationSession::endSession()
{
    // the session ends, but the document stays open
    const bool wasActive = m_d->isActive;

    m_d->isActive = false;
    m_d->isEnding = false;
    m_d->peers.clear();
    m_d->incomingUpdates.clear();

    if (m_d->document) {
        m_d->document->disconnect(this);
        m_d->document->undoStack()->disconnect(this);
        if (m_d->document->image()) {
            m_d->document->image()->disconnect(this);

            KisCollaborationUndoStore *undoStore =
                dynamic_cast<KisCollaborationUndoStore*>(m_d->document->image()->undoStore());
            if (undoStore) {
                undoStore->detachSession();
            }
        }
    }

    // the actions whose changes are not captured are not undone anymore
    {
        QMutexLocker locker(&m_d->queueMutex);
        Q_FOREACH (KisCollaborationActionDataSP action, m_d->awaitingActions) {
            action->touchesSynchronizedState = true;
        }
        Q_FOREACH (const QueuedChange &queued, m_d->queuedChanges) {
            if (queued.action) {
                queued.action->touchesSynchronizedState = true;
            }
        }
        m_d->awaitingActions.clear();
        m_d->queuedChanges.clear();
    }

    if (wasActive) {
        Q_EMIT sigPeersChanged();
        Q_EMIT sigCursorsChanged();
    }
    Q_EMIT sigSessionEnded(m_d->endReason);

    deleteLater();
}

void KisCollaborationSession::slotDocumentDestroyed()
{
    m_d->document = nullptr;
    leave();
}
