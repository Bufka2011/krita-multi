/*
 *  SPDX-FileCopyrightText: 2026 Krita Developers
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KISCOLLABORATIONUNDOSTORE_H
#define KISCOLLABORATIONUNDOSTORE_H

#include <QRecursiveMutex>
#include <QSharedPointer>

#include "kis_document_undo_store.h"

class KisCollaborationSession;
class KisCollaborationSynchronizer;

/**
 * The undo store of a shared image. Every command of the local user is
 * wrapped into a KisCollaborationActionCommand, and the changes it has made
 * are captured right after it is added, so that they could be undone later
 * without touching the changes of the other users.
 *
 * The commands of the strokes are added from the threads of the strokes,
 * when no other stroke can change the image.
 */
class KisCollaborationUndoStore : public KisDocumentUndoStore
{
public:
    KisCollaborationUndoStore(KisDocument *document,
                              QSharedPointer<KisCollaborationSynchronizer> synchronizer,
                              KisCollaborationSession *session);

    const KUndo2Command* presentCommand() override;
    void addCommand(KUndo2Command *command) override;
    void beginMacro(const KUndo2MagicString &macroName) override;
    void endMacro() override;

    /**
     * The session has ended, the commands are added as they are from now on
     */
    void detachSession();

private:
    KisDocument *m_document;
    QSharedPointer<KisCollaborationSynchronizer> m_synchronizer;
    KisCollaborationSession *m_session;
    int m_macroDepth {0};

    // a command may add other commands while it is added
    QRecursiveMutex m_mutex;
};

#endif // KISCOLLABORATIONUNDOSTORE_H
