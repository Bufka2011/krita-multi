/*
 *  SPDX-FileCopyrightText: 2026 Krita Developers
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KISCOLLABORATIONTILESCOMMAND_H
#define KISCOLLABORATIONTILESCOMMAND_H

#include <kundo2command.h>
#include <kis_types.h>
#include <kis_paint_device.h>
#include <kis_datamanager.h>

#include "KisCollaborationUpdate.h"

/**
 * Writes the tiles received from another peer into a frame of a
 * paint device. The command works directly with the data manager
 * of the frame, so it can modify frames that are not the current
 * one.
 *
 * The command is executed once and is not undone: the changes of the
 * others are not in the undo history of the local user. No memento is
 * taken, the tiles history of the device belongs to the local commands.
 */
class KisCollaborationTilesCommand : public KUndo2Command
{
public:
    /**
     * @param frameId id of the frame to write to or -1 if the device
     *        has no animation
     */
    KisCollaborationTilesCommand(KisNodeSP node,
                                 KisPaintDeviceSP device,
                                 int frameId,
                                 const KisCollaborationUpdate::DeviceTiles &tiles,
                                 KUndo2Command *parent = nullptr);
    ~KisCollaborationTilesCommand() override;

    void redo() override;

private:
    void writeTiles();
    void setOffset(const QPoint &offset);
    void notifyChanged();

private:
    KisNodeSP m_node;
    KisPaintDeviceSP m_device;
    int m_frameId {-1};
    KisDataManagerSP m_dataManager;

    KisCollaborationUpdate::DeviceTiles m_tiles;
    QRect m_dirtyRect;
    bool m_updateWholeDevice {false};
};

#endif // KISCOLLABORATIONTILESCOMMAND_H
