/*
 *  SPDX-FileCopyrightText: 2026 Krita Developers
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KISCOLLABORATIONSESSION_H
#define KISCOLLABORATIONSESSION_H

#include <QColor>
#include <QHash>
#include <QImage>
#include <QObject>
#include <QPair>
#include <QPointer>
#include <QPointF>
#include <QRegion>
#include <QScopedPointer>

#include <kritaui_export.h>

#include "KisCollaborationActionCommand.h"

class KisDocument;
class KisCollaborationConnection;
struct KisCollaborationChange;

/**
 * A collaboration session lets several users edit the same document
 * over the network at the same time.
 *
 * One of the users hosts the session: Krita listens on a TCP port and
 * shares the current document with everybody who connects to it. The
 * other users join the session: they receive a copy of the document and
 * from then on every change made by any user is sent to all the others,
 * see KisCollaborationSynchronizer. The users also see the cursors of
 * each other.
 *
 * The session of a document is a child of the document and ends together
 * with it.
 */
class KRITAUI_EXPORT KisCollaborationSession : public QObject
{
    Q_OBJECT
public:
    /// The size of a StrokePreviewTile in image pixels
    static const int StrokePreviewTileSize = 256;

    /**
     * A square piece of the image with the latest pixels of the strokes
     * another user is still painting. The pixels replace the pixels of
     * the image, the transparent ones show the canvas background.
     */
    struct StrokePreviewTile {
        /// the image area of the tile
        QRect rect;
        /// the image pixels of the tile covered by the strokes
        QRegion coverage;
        /// sRGB pixels in QImage::Format_ARGB32_Premultiplied
        QImage image;
        /// the number of the latest stroke painted on the tile
        quint32 stroke {0};
    };

    /// the tiles by their column and row
    typedef QHash<QPair<int, int>, StrokePreviewTile> StrokePreviewTiles;

    struct Peer {
        quint32 id {0};
        QString name;
        QColor color;
        bool cursorVisible {false};
        QPointF cursorPosition;
        /// the strokes being painted
        StrokePreviewTiles strokePreview;
    };

public:
    KisCollaborationSession(const QString &userName, QObject *parent = nullptr);
    ~KisCollaborationSession() override;

    /**
     * Starts sharing \p document with the users that connect to \p port.
     * If \p password is not empty, the users should know it to join.
     */
    bool startHosting(KisDocument *document, quint16 port, const QString &password, QString *errorMessage);

    /**
     * Connects to a session hosted on \p address. sigDocumentReceived()
     * is emitted when the copy of the shared document has arrived.
     */
    void join(const QString &address, quint16 port, const QString &password);

    /**
     * Ends the session. The document stays open, but stops being shared.
     * The changes already received from the others are applied first, if
     * the image is busy, the session ends a bit later.
     */
    void leave();

    /**
     * @return the session that shares \p document or null
     */
    static KisCollaborationSession *sessionForDocument(KisDocument *document);

    bool isHost() const;
    bool isActive() const;

    KisDocument *document() const;
    QString userName() const;

    /// @return the port the host is listening on
    quint16 port() const;

    /// @return the other users of the session
    QList<Peer> peers() const;

    /**
     * Tells the other users where the cursor of this user is,
     * \p position is in image pixels.
     */
    void setCursor(const QPointF &position, bool visible);

    /**
     * Tells if the user is pressing a mouse or pen button on the canvas.
     * The strokes painted meanwhile are shown to the others while they
     * are being painted, not only when they are finished.
     */
    void setPainting(bool painting);

    /**
     * Sends the local changes and applies the remote ones right away
     * if the image is idle. Normally it happens automatically, the
     * function is mostly useful for testing.
     *
     * @return false if the image is busy or a synchronization is already
     *         running, the synchronization is postponed then
     */
    bool synchronize();

    /**
     * Captures the changes made by the command just added to the undo
     * history into \p action. It is called by KisCollaborationUndoStore,
     * from the thread of a stroke too.
     */
    void captureActionChanges(KisCollaborationActionDataSP action);

    /**
     * Captures and sends the local changes that are not captured yet. It must
     * be called from the GUI thread while the image is locked.
     */
    void captureLocalChanges();

    /**
     * Applies the updates that undo or redo an action of the local user and
     * sends the result to the others. It must be called from the GUI thread
     * while the image is locked.
     */
    void applyLocalUpdates(const QVector<KisCollaborationUpdate> &updates, const QString &actionName);

Q_SIGNALS:
    /// The client has received the shared document, the session is active now
    void sigDocumentReceived(KisDocument *document);

    void sigPeersChanged();
    void sigCursorsChanged();

    /// The strokes the other users are painting have changed
    void sigStrokePreviewsChanged();

    /// The session has ended, \p reason is empty if it was ended by the user
    void sigSessionEnded(const QString &reason);

    /// Some changes could not be sent to the other users
    void sigSynchronizationFailed(const QString &message);

private Q_SLOTS:
    void slotNewConnection();
    void slotMessageReceived(const QByteArray &message);
    void slotConnectionClosed(const QString &errorString);
    void slotUndoIndexChanged(int index);
    void slotRequestSynchronization();
    void slotImageUpdated(const QRect &rect);
    void slotClearFinishedStrokePreviews();
    void slotSynchronize();
    void slotSendCursor();
    void slotDocumentDestroyed();

private:
    void welcomeJoiningPeers(const QByteArray &documentData);
    void captureChangesLocked(KisCollaborationActionDataSP action, bool checkContent, const QString &actionName);
    void flushQueuedChanges();
    void handleChange(KisCollaborationChange *change, KisCollaborationActionDataSP action, const QString &actionName);
    void sendUpdate(const KisCollaborationUpdate &update);
    QList<quint32> strokePreviewTargets() const;
    KisCollaborationConnection *connectionForTarget(quint32 peerId) const;
    QByteArray createStrokePreviewMessage(const QRegion &region) const;
    void sendStrokePreview();
    void sendStrokePreviewEnd();
    void receiveStrokePreview(quint32 authorId, const QByteArray &previewData);
    void receiveStrokePreviewEnd(quint32 authorId, quint32 stroke);
    void finishStrokePreview(quint32 authorId, quint32 stroke);
    void installUndoStore();
    void closeConnections();
    void endWhenReceivedUpdatesApplied();
    void endSession();

private:
    struct Private;
    const QScopedPointer<Private> m_d;
};

#endif // KISCOLLABORATIONSESSION_H
