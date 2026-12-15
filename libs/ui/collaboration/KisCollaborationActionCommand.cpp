/*
 *  SPDX-FileCopyrightText: 2026 Krita Developers
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisCollaborationActionCommand.h"

#include <klocalizedstring.h>

#include "KisCollaborationSession.h"
#include "KisCollaborationSynchronizer.h"

KisCollaborationActionCommand::KisCollaborationActionCommand(KUndo2Command *command,
                                                             KisCollaborationActionDataSP data,
                                                             QSharedPointer<KisCollaborationSynchronizer> synchronizer,
                                                             KisCollaborationSession *session)
    : KUndo2Command(command->text())
    , m_command(command)
    , m_data(data)
    , m_synchronizer(synchronizer)
    , m_session(session)
{
}

KisCollaborationActionCommand::~KisCollaborationActionCommand()
{
}

void KisCollaborationActionCommand::undo()
{
    // the changes of the action may be not captured yet
    if (m_session) {
        m_session->captureLocalChanges();
    }

    if (!m_data->touchesSynchronizedState) {
        m_command->undo();
        return;
    }

    QVector<KisCollaborationUpdate> updates;
    for (int i = m_data->reverse.size() - 1; i >= 0; i--) {
        updates.append(m_data->reverse[i]);
    }

    applyUpdates(updates, i18nc("@info:undo the name of an undone action", "Undo %1", text().toString()));
}

void KisCollaborationActionCommand::redo()
{
    if (m_firstRedo || !m_data->touchesSynchronizedState) {
        m_firstRedo = false;
        m_command->redo();
        return;
    }

    applyUpdates(m_data->forward, text().toString());
}

void KisCollaborationActionCommand::applyUpdates(const QVector<KisCollaborationUpdate> &updates,
                                                 const QString &actionName)
{
    if (m_session) {
        m_session->applyLocalUpdates(updates, actionName);
        return;
    }

    // the session has ended, the document is not shared anymore
    Q_FOREACH (const KisCollaborationUpdate &update, updates) {
        m_synchronizer->applyUpdate(update, KisCollaborationSynchronizer::LocalUpdate);
    }
}

int KisCollaborationActionCommand::id() const
{
    return m_command->id();
}

bool KisCollaborationActionCommand::mergeWith(const KUndo2Command *other)
{
    const KisCollaborationActionCommand *action = dynamic_cast<const KisCollaborationActionCommand*>(other);
    if (!action) return false;

    // the changes of the merged command are captured into this action, see KisCollaborationUndoStore
    if (!m_command->mergeWith(action->m_command.data())) return false;

    setText(m_command->text());
    return true;
}

int KisCollaborationActionCommand::timedId() const
{
    return -1;
}

const KUndo2Command *KisCollaborationActionCommand::command() const
{
    return m_command.data();
}

KisCollaborationActionDataSP KisCollaborationActionCommand::data() const
{
    return m_data;
}
