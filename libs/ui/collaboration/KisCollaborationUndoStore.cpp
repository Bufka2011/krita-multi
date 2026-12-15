/*
 *  SPDX-FileCopyrightText: 2026 Krita Developers
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisCollaborationUndoStore.h"

#include <QMutexLocker>

#include <kundo2stack.h>

#include "KisDocument.h"

#include "KisCollaborationActionCommand.h"
#include "KisCollaborationSession.h"
#include "KisCollaborationSynchronizer.h"

KisCollaborationUndoStore::KisCollaborationUndoStore(KisDocument *document,
                                                     QSharedPointer<KisCollaborationSynchronizer> synchronizer,
                                                     KisCollaborationSession *session)
    : KisDocumentUndoStore(document)
    , m_document(document)
    , m_synchronizer(synchronizer)
    , m_session(session)
{
}

const KUndo2Command* KisCollaborationUndoStore::presentCommand()
{
    // the strokes compare the present command with their own ones
    const KUndo2Command *command = KisDocumentUndoStore::presentCommand();
    const KisCollaborationActionCommand *action = dynamic_cast<const KisCollaborationActionCommand*>(command);

    return action ? action->command() : command;
}

void KisCollaborationUndoStore::addCommand(KUndo2Command *command)
{
    if (!command) return;

    QMutexLocker locker(&m_mutex);

    if (!m_session) {
        KisDocumentUndoStore::addCommand(command);
        return;
    }

    KisCollaborationActionDataSP data(new KisCollaborationActionData());
    KUndo2Stack *undoStack = m_document->undoStack();
    const int index = undoStack->index();

    KisDocumentUndoStore::addCommand(new KisCollaborationActionCommand(command, data, m_synchronizer, m_session));

    /**
     * The command may be merged with the previous one, e.g. a change of
     * the opacity of a layer. Its changes belong to the previous action then.
     */
    if (m_macroDepth == 0 && undoStack->index() == index && index > 0) {
        const KisCollaborationActionCommand *previous =
            dynamic_cast<const KisCollaborationActionCommand*>(undoStack->command(index - 1));

        if (previous) {
            data = previous->data();
        }
    }

    m_session->captureActionChanges(data);
}

void KisCollaborationUndoStore::beginMacro(const KUndo2MagicString &macroName)
{
    QMutexLocker locker(&m_mutex);
    m_macroDepth++;
    KisDocumentUndoStore::beginMacro(macroName);
}

void KisCollaborationUndoStore::endMacro()
{
    QMutexLocker locker(&m_mutex);
    m_macroDepth--;
    KisDocumentUndoStore::endMacro();
}

void KisCollaborationUndoStore::detachSession()
{
    QMutexLocker locker(&m_mutex);
    m_session = nullptr;
}
