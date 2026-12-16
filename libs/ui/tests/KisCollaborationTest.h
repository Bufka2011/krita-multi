/*
 *  SPDX-FileCopyrightText: 2026 Krita Developers
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef KISCOLLABORATIONTEST_H
#define KISCOLLABORATIONTEST_H

#include <simpletest.h>

class KisCollaborationTest : public QObject
{
    Q_OBJECT
private Q_SLOTS:
    void initTestCase();
    void testUpdateSerialization();
    void testJoin();
    void testWrongPassword();
    void testPainting();
    void testLayerStructure();
    void testConcurrentLayerCreation();
    void testCloneLayers();
    void testNodeProperties();
    void testUndo();
    void testUndoLayers();
    void testActiveLayerIsKept();
    void testConcurrentPainting();
    void testThreeUsers();
    void testImageSizeAndColorSpace();
    void testGuides();
    void testMasks();
    void testVectorLayer();
    void testAnimationFrames();
    void testCursors();
    void testStrokePreview();
    void testStrokePreviewTransparency();
    void testStrokePreviewOfNextStroke();
    void testLeave();
    void testDisconnectWithQueuedUpdates();
    void testLeaveWithQueuedUpdates();
};

#endif // KISCOLLABORATIONTEST_H
