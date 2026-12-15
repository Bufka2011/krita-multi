/*
 *  SPDX-FileCopyrightText: 2026 Krita Developers
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KISCOLLABORATIONACTIONCOMMAND_H
#define KISCOLLABORATIONACTIONCOMMAND_H

#include <QPointer>
#include <QScopedPointer>
#include <QSharedPointer>
#include <QVector>

#include <kundo2command.h>

#include "KisCollaborationUpdate.h"

class KisCollaborationSession;
class KisCollaborationSynchronizer;

/**
 * The changes of the shared document made by one action of the local user
 */
struct KisCollaborationActionData
{
    /// the updates that make the changes, in the order they were made
    QVector<KisCollaborationUpdate> forward;

    /// the updates that revert them, forward[i] is reverted by reverse[i]
    QVector<KisCollaborationUpdate> reverse;

    /// true if the action has touched the shared document at all
    bool touchesSynchronizedState {false};
};

typedef QSharedPointer<KisCollaborationActionData> KisCollaborationActionDataSP;

/**
 * KisCollaborationActionCommand wraps a command of the local user while
 * the document is shared, see KisCollaborationUndoStore.
 *
 * The changes of the other users are not in the undo history, so the
 * command may not be the last one that has changed the document. Krita's
 * commands cannot be undone in such a case: e.g. a paint device can only
 * roll back its last transaction. Instead, the action is undone by writing
 * the old values of the values it has changed, and redone by writing the
 * new ones. The result is sent to the others as any other change.
 *
 * An action that has not touched the shared document, e.g. a change of
 * the global selection, is undone by the wrapped command itself.
 */
class KisCollaborationActionCommand : public KUndo2Command
{
public:
    KisCollaborationActionCommand(KUndo2Command *command,
                                  KisCollaborationActionDataSP data,
                                  QSharedPointer<KisCollaborationSynchronizer> synchronizer,
                                  KisCollaborationSession *session);
    ~KisCollaborationActionCommand() override;

    void undo() override;
    void redo() override;

    int id() const override;
    bool mergeWith(const KUndo2Command *other) override;

    /// the action is merged with others only by id(), see mergeWith()
    int timedId() const override;

    const KUndo2Command *command() const;
    KisCollaborationActionDataSP data() const;

private:
    void applyUpdates(const QVector<KisCollaborationUpdate> &updates, const QString &actionName);

private:
    QScopedPointer<KUndo2Command> m_command;
    KisCollaborationActionDataSP m_data;
    QSharedPointer<KisCollaborationSynchronizer> m_synchronizer;
    QPointer<KisCollaborationSession> m_session;
    bool m_firstRedo {true};
};

#endif // KISCOLLABORATIONACTIONCOMMAND_H
