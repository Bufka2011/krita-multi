/*
 *  SPDX-FileCopyrightText: 2026 Krita Developers
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KISCOLLABORATIONSYNCHRONIZER_H
#define KISCOLLABORATIONSYNCHRONIZER_H

#include <QObject>
#include <QScopedPointer>
#include <QStringList>

#include <kis_types.h>
#include <kritaui_export.h>

#include "KisCollaborationUpdate.h"

class KisDocument;

/**
 * A change of the document made by the local user
 */
struct KRITAUI_EXPORT KisCollaborationChange
{
    /// the update that makes the change, it is sent to the others
    KisCollaborationUpdate forward;

    /// the update that reverts the change
    KisCollaborationUpdate reverse;

    /// the nodes saved into the updates by KisCollaborationSynchronizer::saveNodes()
    KisNodeList forwardNodes;
    KisNodeList reverseNodes;

    /**
     * True if the change has touched the synchronized state of the document,
     * even if no value has changed, e.g. a stroke has painted the same color
     */
    bool touchesSynchronizedState {false};
};

/**
 * KisCollaborationSynchronizer keeps a document in sync with the copies
 * of the same document owned by other users.
 *
 * It remembers the "synchronized state" of the document, i.e. the state
 * all the other users know about. captureChanges() compares the document
 * with this state and returns the difference, applyUpdate() applies the
 * difference received from another user. All the methods must be called
 * while nothing else changes the image: from the GUI thread while the image
 * is locked with a barrier lock. captureChanges() may also be called when a
 * stroke has finished, see KisCollaborationUndoStore.
 *
 * Pixels are compared tile by tile. The synchronized state keeps shallow
 * copies of the paint devices that share the tile data with the original
 * devices, so an unchanged tile is recognized by its tile data being shared
 * with the copy, without comparing any pixels.
 *
 * Every user has an own undo history: the changes received from other
 * users are not added to it. captureChanges() returns the old values of the
 * changed ones too, undoing a change of the local user applies them as a new
 * local change, see KisCollaborationActionCommand.
 *
 * Conflicts are resolved by the host: it applies the updates in the order
 * they arrive and sends them to everybody in that order. A client applies
 * its own changes immediately, so it has to ignore the changes of other
 * users that touch the same values until the host confirms its own update
 * (see addPendingUpdate()). Since the host applies the updates in the same
 * order, the last update to a value wins everywhere.
 */
class KRITAUI_EXPORT KisCollaborationSynchronizer : public QObject
{
    Q_OBJECT
public:
    explicit KisCollaborationSynchronizer(KisDocument *document, QObject *parent = nullptr);
    ~KisCollaborationSynchronizer() override;

    /**
     * Takes the current state of the document as the synchronized one
     */
    void resetSynchronizedState();

    /**
     * @return the changes made to the document since the last call, the
     *         changes become a part of the synchronized state. The nodes
     *         to be sent whole are not saved yet, see saveNodes().
     *
     * @param checkContent if true, the content that cannot be compared
     *        cheaply (vector shapes, filter configurations, animation
     *        keyframes...) is compared as well. It should be done after
     *        every new action in the undo stack.
     */
    KisCollaborationChange captureChanges(bool checkContent);

    /**
     * Saves the nodes of \p change into its updates. It must be called from
     * the GUI thread, the nodes are saved with a temporary document.
     */
    void saveNodes(KisCollaborationChange *change);

    /**
     * Adds a full description of the layer structure to \p update
     */
    void addStructureSnapshot(KisCollaborationUpdate *update) const;

    enum UpdateSource {
        /// the update is received from another user
        RemoteUpdate,

        /**
         * the update undoes or redoes a change of the local user, it is
         * not a part of the synchronized state until captureChanges()
         */
        LocalUpdate
    };

    /**
     * Applies \p update. The changes are not added to the undo history.
     */
    void applyUpdate(const KisCollaborationUpdate &update, UpdateSource source);

    /**
     * Remembers the changes of \p update sent to the host with the
     * number \p sequence as not yet confirmed by the host
     */
    void addPendingUpdate(const KisCollaborationUpdate &update, quint32 sequence);

    /**
     * The host has applied all the updates up to \p sequence
     */
    void confirmPendingUpdates(quint32 sequence);

    bool hasPendingUpdates() const;

    /**
     * @return the names of the nodes that could not be saved for the other
     *         users since the last call. A node is tried a few times before
     *         it gets here, then again only after it changes.
     */
    QStringList takeFailedNodes();

private:
    struct Private;
    const QScopedPointer<Private> m_d;
};

#endif // KISCOLLABORATIONSYNCHRONIZER_H
