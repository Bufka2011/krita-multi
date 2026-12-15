/*
 *  SPDX-FileCopyrightText: 2026 Krita Developers
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "KisCollaborationSynchronizer.h"

#include <QDebug>
#include <QHash>
#include <QSet>

#include <klocalizedstring.h>
#include <KoColorSpace.h>
#include <KoColorSpaceRegistry.h>
#include <KoColorProfile.h>

#include <kis_command_utils.h>
#include <kis_image.h>
#include <kis_image_animation_interface.h>
#include <kis_layer.h>
#include <kis_clone_layer.h>
#include <kis_node.h>
#include <kis_paint_device.h>
#include <kis_paint_device_frames_interface.h>
#include <kis_datamanager.h>
#include <kis_raster_keyframe_channel.h>
#include <kis_post_execution_undo_adapter.h>
#include <kis_undo_adapter.h>
#include <KoShapeControllerBase.h>
#include <kis_time_span.h>
#include <commands/kis_image_layer_add_command.h>
#include <commands/kis_image_layer_remove_command.h>
#include <commands_new/kis_image_resize_command.h>
#include <commands_new/kis_image_set_resolution_command.h>
#include <commands_new/KisImageAnimSettingCommand.h>
#include <commands_new/KisChangeCloneLayersCommand.h>

#include "KisDocument.h"
#include "KisPart.h"
#include "kis_guides_config.h"
#include "flake/kis_shape_layer.h"
#include "flake/kis_dummies_facade_base.h"

#include "KisCollaborationUtils.h"
#include "KisCollaborationTilesCommand.h"
#include "KisCollaborationMoveNodeCommand.h"
#include "KisCollaborationNodePropertiesCommand.h"

namespace {

struct FrameState {
    KisDataManagerSP dataManager;
    QPoint offset;
};

struct NodeState {
    KisNodeSP node;
    QVariantMap properties;
    QByteArray fingerprint;
    QMap<int, FrameState> frames;

    /// the rendered shapes of a vector layer, they change when the shapes change
    KisDataManagerSP shapesProjection;

    /**
     * The node saved the last time it was sent or received, the pixels may be
     * older. It reverts the changes of the content, see captureChanges().
     */
    QByteArray content;
};

struct TileKey {
    QUuid uuid;
    int frameTime;
    int col;
    int row;

    bool operator==(const TileKey &rhs) const {
        return uuid == rhs.uuid && frameTime == rhs.frameTime && col == rhs.col && row == rhs.row;
    }
};

uint qHash(const TileKey &key, uint seed = 0)
{
    return ::qHash(key.uuid, seed) ^ ::qHash(key.frameTime) ^ ::qHash(key.col * 65537 + key.row);
}

typedef QPair<QUuid, QString> PropertyKey;
typedef QPair<QUuid, int> DeviceKey;

struct PendingTile {
    quint32 sequence;
    QByteArray data;
    QByteArray mask;
};

struct PendingProperty {
    quint32 sequence;
    QVariant value;
};

struct PendingDevice {
    quint32 sequence;
    QPoint offset;
    QByteArray defaultPixel;
};

/// how many times a node that cannot be saved is tried before giving up
const int MaxSaveAttempts = 3;

int floorDivide(int value, int divisor)
{
    return value >= 0 ? value / divisor : -((-value - 1) / divisor) - 1;
}

QRect tileRect(int col, int row)
{
    return QRect(col * KisTileData::WIDTH, row * KisTileData::HEIGHT,
                 KisTileData::WIDTH, KisTileData::HEIGHT);
}

KisDataManagerSP shallowCopy(KisDataManagerSP dataManager)
{
    KisDataManagerSP copy = new KisDataManager(dataManager->pixelSize(), dataManager->defaultPixel());
    copy->bitBltRough(dataManager.data(), dataManager->extent());
    return copy;
}

QByteArray defaultPixelBytes(KisDataManagerSP dataManager)
{
    return QByteArray(reinterpret_cast<const char*>(dataManager->defaultPixel()), dataManager->pixelSize());
}

/**
 * @return the tiles of \p current that do not share their data with \p synchronized
 */
QVector<QPoint> changedTiles(KisDataManagerSP current, KisDataManagerSP synchronized)
{
    QVector<QPoint> tiles;

    const QRect rect = current->extent() | synchronized->extent();
    if (rect.isEmpty()) return tiles;

    const int firstColumn = floorDivide(rect.left(), KisTileData::WIDTH);
    const int lastColumn = floorDivide(rect.right(), KisTileData::WIDTH);
    const int firstRow = floorDivide(rect.top(), KisTileData::HEIGHT);
    const int lastRow = floorDivide(rect.bottom(), KisTileData::HEIGHT);

    for (int row = firstRow; row <= lastRow; row++) {
        for (int column = firstColumn; column <= lastColumn; column++) {
            bool currentExists = false;
            bool synchronizedExists = false;

            KisTileSP currentTile = current->getReadOnlyTileLazy(column, row, currentExists);
            KisTileSP synchronizedTile = synchronized->getReadOnlyTileLazy(column, row, synchronizedExists);

            if (!currentExists && !synchronizedExists) continue;
            if (currentExists && synchronizedExists &&
                currentTile->tileData() == synchronizedTile->tileData()) continue;

            tiles.append(QPoint(column, row));
        }
    }

    return tiles;
}

QByteArray readTile(KisDataManagerSP dataManager, int col, int row)
{
    const QRect rect = tileRect(col, row);
    QByteArray pixels(rect.width() * rect.height() * dataManager->pixelSize(), 0);
    dataManager->readBytes(reinterpret_cast<quint8*>(pixels.data()),
                           rect.x(), rect.y(), rect.width(), rect.height());
    return pixels;
}

/**
 * Describes the pixels of a tile changed since the synchronized state. Only
 * the changed pixels are written by the other users, so that the changes
 * made by several users in the same tile at the same time are all kept.
 * \p oldTile gets the old values of the same pixels.
 *
 * @return false if no pixel has changed
 */
bool tileChange(KisDataManagerSP current, KisDataManagerSP synchronized, int col, int row,
                KisCollaborationUpdate::Tile *tile, KisCollaborationUpdate::Tile *oldTile)
{
    const int pixelSize = current->pixelSize();
    const QByteArray pixels = readTile(current, col, row);
    const QByteArray oldPixels = readTile(synchronized, col, row);
    const int pixelsCount = pixels.size() / pixelSize;

    QByteArray mask(pixelsCount, 0);
    int changedPixels = 0;

    for (int i = 0; i < pixelsCount; i++) {
        if (memcmp(pixels.constData() + i * pixelSize, oldPixels.constData() + i * pixelSize, pixelSize) != 0) {
            mask[i] = 1;
            changedPixels++;
        }
    }

    if (changedPixels == 0) return false;

    bool exists = false;
    current->getReadOnlyTileLazy(col, row, exists);

    bool oldExists = false;
    synchronized->getReadOnlyTileLazy(col, row, oldExists);

    tile->col = col;
    tile->row = row;
    tile->data = exists ? qCompress(pixels, 1) : QByteArray();
    tile->mask = changedPixels < pixelsCount ? qCompress(mask, 1) : QByteArray();

    oldTile->col = col;
    oldTile->row = row;
    oldTile->data = oldExists ? qCompress(oldPixels, 1) : QByteArray();
    oldTile->mask = tile->mask;

    return true;
}

KisDataManagerSP frameDataManager(KisPaintDeviceSP device, int frameId)
{
    return frameId >= 0 ? device->framesInterface()->frameDataManager(frameId) : device->dataManager();
}

QPoint frameOffset(KisPaintDeviceSP device, int frameId)
{
    return frameId >= 0 ? device->framesInterface()->frameOffset(frameId) : device->offset();
}

/**
 * Copies the pixels of \p from into the frames of \p to with the same time
 * and color space
 */
void copyPixels(KisNodeSP from, KisNodeSP to)
{
    KisPaintDeviceSP source = KisCollaborationUtils::synchronizedDevice(from);
    KisPaintDeviceSP destination = KisCollaborationUtils::synchronizedDevice(to);
    if (!source || !destination || !(*source->colorSpace() == *destination->colorSpace())) return;

    const QMap<int, int> sourceFrames = KisCollaborationUtils::deviceFrames(source);
    const QMap<int, int> destinationFrames = KisCollaborationUtils::deviceFrames(destination);

    for (auto it = destinationFrames.constBegin(); it != destinationFrames.constEnd(); ++it) {
        if (!sourceFrames.contains(it.key())) continue;

        KisDataManagerSP sourceData = frameDataManager(source, sourceFrames[it.key()]);
        KisDataManagerSP destinationData = frameDataManager(destination, it.value());

        destinationData->clear();
        destinationData->setDefaultPixel(sourceData->defaultPixel());
        destinationData->bitBltRough(sourceData.data(), sourceData->extent());

        if (it.key() >= 0) {
            destination->framesInterface()->setFrameOffset(it.value(), frameOffset(source, sourceFrames[it.key()]));
        } else {
            destination->moveTo(source->offset());
        }
    }
}

bool isAncestor(KisNodeSP ancestor, KisNodeSP node)
{
    for (KisNodeSP parent = node->parent(); parent; parent = parent->parent()) {
        if (parent == ancestor) return true;
    }
    return false;
}

KisNodeSP topSynchronizedChild(KisNodeSP parent, KisNodeSP except)
{
    for (KisNodeSP child = parent->lastChild(); child; child = child->prevSibling()) {
        if (child != except && KisCollaborationUtils::isSynchronizedNode(child)) return child;
    }
    return KisNodeSP();
}

bool hasAncestorIn(KisNodeSP node, const QSet<QUuid> &uuids)
{
    for (KisNodeSP parent = node->parent(); parent; parent = parent->parent()) {
        if (uuids.contains(parent->uuid())) return true;
    }
    return false;
}

}

struct KisCollaborationSynchronizer::Private
{
    KisDocument *document {nullptr};

    /**
     * The temporary document the nodes are serialized in. It is created once:
     * every deleted document releases the memory pools of the tiles, which is
     * not safe while the shared image is being updated.
     */
    QScopedPointer<KisDocument> workDocument;

    QVariantMap imageProperties;
    QVector<KisCollaborationUpdate::NodePlacement> structure;
    QHash<QUuid, NodeState> nodes;

    /// the nodes whose place in the layer stack is sent with the next update
    QSet<QUuid> unsentPlacements;

    /// the number of failed attempts to save a node for the others
    QHash<QUuid, int> saveFailures;

    /// the names of the nodes that could not be sent at all
    QStringList failedNodes;

    /// nodes received from other users that are not yet placed in the layer stack
    QHash<QUuid, KisNodeSP> detachedNodes;

    QHash<QString, quint32> pendingImageProperties;
    QHash<QUuid, quint32> pendingContents;
    QHash<PropertyKey, PendingProperty> pendingProperties;
    QHash<DeviceKey, PendingDevice> pendingDevices;
    // every update of a tile is kept to be applied again in the same order
    QHash<TileKey, QVector<PendingTile>> pendingTiles;
    quint32 pendingStructure {0};

    KisImageSP image() const {
        return document->image();
    }

    QVariantMap readImageProperties() const;
    QVector<KisCollaborationUpdate::NodePlacement> readStructure() const;
    NodeState createNodeState(KisNodeSP node) const;
    void refreshNodeState(KisNodeSP node, const QByteArray &content = QByteArray());
    bool shapesRerendered(NodeState *state, KisNodeSP node) const;
    void captureDeviceChanges(KisNodeSP node, NodeState *state, KisCollaborationChange *change) const;

    QHash<QUuid, KisNodeSP> nodesByUuid() const;

    /// the number of commands executed by the current applyUpdate()
    int executedCommands {0};

    void executeCommand(KisCommandUtils::CompositeCommand *parent, KUndo2Command *command);

    void applyImageProperties(QVariantMap properties,
                              bool skipPending,
                              KisCommandUtils::CompositeCommand *command,
                              const KoColorSpace **newColorSpace,
                              KisGuidesConfig *newGuides,
                              bool *guidesChanged);
    void linkCloneSource(KisNodeSP node,
                         const QHash<QUuid, KisNodeSP> &receivedNodes,
                         const QHash<QUuid, KisNodeSP> &nodes) const;
    void replaceNode(KisNodeSP oldNode, KisNodeSP newNode, KisCommandUtils::CompositeCommand *command);
    void applyStructure(const KisCollaborationUpdate &update,
                        QHash<QUuid, KisNodeSP> *nodes,
                        QSet<QUuid> *touchedNodes,
                        KisCommandUtils::CompositeCommand *command);
    void applyNodeProperties(KisNodeSP node, QVariantMap properties, bool skipPending,
                             KisCommandUtils::CompositeCommand *command);
    void applyDeviceTiles(KisNodeSP node, KisCollaborationUpdate::DeviceTiles tiles, bool skipPending,
                          KisCommandUtils::CompositeCommand *command);
    void reapplyPendingChanges(KisNodeSP node, KisCommandUtils::CompositeCommand *command);
};

KisCollaborationSynchronizer::KisCollaborationSynchronizer(KisDocument *document, QObject *parent)
    : QObject(parent)
    , m_d(new Private)
{
    m_d->document = document;
    m_d->workDocument.reset(KisPart::instance()->createTemporaryDocument());
}

KisCollaborationSynchronizer::~KisCollaborationSynchronizer()
{
}

QVariantMap KisCollaborationSynchronizer::Private::readImageProperties() const
{
    KisImageSP image = this->image();
    QVariantMap properties;

    properties["width"] = image->width();
    properties["height"] = image->height();
    properties["xRes"] = image->xRes();
    properties["yRes"] = image->yRes();

    const KoColorSpace *colorSpace = image->colorSpace();
    properties["colorSpace"] = QStringList({colorSpace->colorModelId().id(),
                                            colorSpace->colorDepthId().id(),
                                            colorSpace->profile() ? colorSpace->profile()->name() : QString()});

    KisImageAnimationInterface *animation = image->animationInterface();
    properties["framerate"] = animation->framerate();
    properties["startFrame"] = animation->documentPlaybackRange().start();
    properties["endFrame"] = animation->documentPlaybackRange().end();

    // only the positions of the guides are shared, showing and snapping is up to every user
    QVariantList horizontalGuides;
    Q_FOREACH (qreal position, document->guidesConfig().horizontalGuideLines()) {
        horizontalGuides.append(position);
    }
    QVariantList verticalGuides;
    Q_FOREACH (qreal position, document->guidesConfig().verticalGuideLines()) {
        verticalGuides.append(position);
    }
    properties["horizontalGuides"] = horizontalGuides;
    properties["verticalGuides"] = verticalGuides;

    return properties;
}

QVector<KisCollaborationUpdate::NodePlacement> KisCollaborationSynchronizer::Private::readStructure() const
{
    QVector<KisCollaborationUpdate::NodePlacement> structure;
    KisImageSP image = this->image();

    Q_FOREACH (KisNodeSP node, KisCollaborationUtils::synchronizedNodes(image->root())) {
        KisCollaborationUpdate::NodePlacement placement;
        placement.uuid = node->uuid();
        placement.parent = node->parent() == image->root() ? QUuid() : node->parent()->uuid();

        KisNodeSP below = KisCollaborationUtils::synchronizedSiblingBelow(node);
        placement.above = below ? below->uuid() : QUuid();

        structure.append(placement);
    }

    return structure;
}

NodeState KisCollaborationSynchronizer::Private::createNodeState(KisNodeSP node) const
{
    NodeState state;
    state.node = node;
    state.properties = KisCollaborationUtils::nodeProperties(node);
    state.fingerprint = KisCollaborationUtils::nodeFingerprint(node);

    KisPaintDeviceSP device = KisCollaborationUtils::synchronizedDevice(node);
    if (device) {
        const QMap<int, int> frames = KisCollaborationUtils::deviceFrames(device);
        for (auto it = frames.constBegin(); it != frames.constEnd(); ++it) {
            FrameState frame;
            frame.dataManager = shallowCopy(frameDataManager(device, it.value()));
            frame.offset = frameOffset(device, it.value());
            state.frames.insert(it.key(), frame);
        }
    }

    if (node->inherits("KisShapeLayer") && node->projection()) {
        state.shapesProjection = shallowCopy(node->projection()->dataManager());
    }

    return state;
}

void KisCollaborationSynchronizer::Private::refreshNodeState(KisNodeSP node, const QByteArray &content)
{
    NodeState state = createNodeState(node);
    state.content = content.isEmpty() ? nodes.value(node->uuid()).content : content;
    nodes.insert(node->uuid(), state);
}

bool KisCollaborationSynchronizer::Private::shapesRerendered(NodeState *state, KisNodeSP node) const
{
    if (!state->shapesProjection || !node->projection()) return false;

    KisDataManagerSP projection = node->projection()->dataManager();
    if (projection->pixelSize() != state->shapesProjection->pixelSize()) return true;

    const bool rerendered = !changedTiles(projection, state->shapesProjection).isEmpty();
    if (rerendered) {
        state->shapesProjection = shallowCopy(projection);
    }
    return rerendered;
}

void KisCollaborationSynchronizer::Private::captureDeviceChanges(KisNodeSP node,
                                                                 NodeState *state,
                                                                 KisCollaborationChange *change) const
{
    KisPaintDeviceSP device = KisCollaborationUtils::synchronizedDevice(node);
    if (!device) return;

    const QMap<int, int> frames = KisCollaborationUtils::deviceFrames(device);

    for (auto it = frames.constBegin(); it != frames.constEnd(); ++it) {
        const int frameTime = it.key();
        KisDataManagerSP dataManager = frameDataManager(device, it.value());
        FrameState &frame = state->frames[frameTime];

        KisCollaborationUpdate::DeviceTiles tiles;
        tiles.uuid = node->uuid();
        tiles.frameTime = frameTime;
        tiles.offset = frameOffset(device, it.value());
        tiles.defaultPixel = defaultPixelBytes(dataManager);

        KisCollaborationUpdate::DeviceTiles oldTiles;
        oldTiles.uuid = tiles.uuid;
        oldTiles.frameTime = frameTime;
        oldTiles.offset = frame.offset;
        oldTiles.defaultPixel = defaultPixelBytes(frame.dataManager);

        const bool offsetChanged = frameTime >= 0 && tiles.offset != frame.offset;
        const bool defaultPixelChanged = tiles.defaultPixel != oldTiles.defaultPixel;

        const QVector<QPoint> changed = changedTiles(dataManager, frame.dataManager);
        if (offsetChanged || defaultPixelChanged || !changed.isEmpty()) {
            change->touchesSynchronizedState = true;
        }

        Q_FOREACH (const QPoint &tile, changed) {
            KisCollaborationUpdate::Tile newTile;
            KisCollaborationUpdate::Tile oldTile;
            if (tileChange(dataManager, frame.dataManager, tile.x(), tile.y(), &newTile, &oldTile)) {
                tiles.tiles.append(newTile);
                oldTiles.tiles.append(oldTile);
            }
        }

        // the default pixel of the copy is changed after reading the old pixels
        if (defaultPixelChanged) {
            frame.dataManager->setDefaultPixel(dataManager->defaultPixel());
        }

        Q_FOREACH (const QPoint &tile, changed) {
            frame.dataManager->bitBltRough(dataManager.data(), tileRect(tile.x(), tile.y()));
        }

        frame.offset = tiles.offset;

        if (offsetChanged || defaultPixelChanged || !tiles.tiles.isEmpty()) {
            change->forward.devices.append(tiles);
            change->reverse.devices.append(oldTiles);
        }
    }
}

QHash<QUuid, KisNodeSP> KisCollaborationSynchronizer::Private::nodesByUuid() const
{
    QHash<QUuid, KisNodeSP> nodes;
    Q_FOREACH (KisNodeSP node, KisCollaborationUtils::synchronizedNodes(image()->root())) {
        nodes.insert(node->uuid(), node);
    }
    return nodes;
}

void KisCollaborationSynchronizer::resetSynchronizedState()
{
    m_d->imageProperties = m_d->readImageProperties();
    m_d->structure = m_d->readStructure();
    m_d->nodes.clear();
    m_d->detachedNodes.clear();

    Q_FOREACH (KisNodeSP node, KisCollaborationUtils::synchronizedNodes(m_d->image()->root())) {
        NodeState state = m_d->createNodeState(node);

        // a change of the content made by the local user is reverted with it
        state.content = KisCollaborationUtils::serializeNode(node, m_d->image(), m_d->workDocument.data());
        m_d->nodes.insert(node->uuid(), state);
    }
}

KisCollaborationChange KisCollaborationSynchronizer::captureChanges(bool checkContent)
{
    KisCollaborationChange change;
    KisCollaborationUpdate &update = change.forward;
    KisCollaborationUpdate &reverse = change.reverse;

    const QVariantMap imageProperties = m_d->readImageProperties();
    for (auto it = imageProperties.constBegin(); it != imageProperties.constEnd(); ++it) {
        if (m_d->imageProperties.value(it.key()) != it.value()) {
            update.imageProperties.insert(it.key(), it.value());
            reverse.imageProperties.insert(it.key(), m_d->imageProperties.value(it.key()));
        }
    }
    m_d->imageProperties = imageProperties;

    const QVector<KisCollaborationUpdate::NodePlacement> structure = m_d->readStructure();
    {
        QHash<QUuid, KisCollaborationUpdate::NodePlacement> oldPlacements;
        Q_FOREACH (const KisCollaborationUpdate::NodePlacement &placement, m_d->structure) {
            oldPlacements.insert(placement.uuid, placement);
        }

        Q_FOREACH (const KisCollaborationUpdate::NodePlacement &placement, structure) {
            auto it = oldPlacements.find(placement.uuid);

            if (it == oldPlacements.end()) {
                reverse.removedNodes.append(placement.uuid);
            } else if (it->parent != placement.parent || it->above != placement.above) {
                reverse.nodePlacements.append(*it);
            }

            if (m_d->unsentPlacements.contains(placement.uuid) || it == oldPlacements.end() ||
                it->parent != placement.parent || it->above != placement.above) {
                update.nodePlacements.append(placement);
            }
            if (it != oldPlacements.end()) {
                oldPlacements.erase(it);
            }
        }

        // the removed nodes are added back in the order of the old structure
        Q_FOREACH (const KisCollaborationUpdate::NodePlacement &placement, m_d->structure) {
            if (!oldPlacements.contains(placement.uuid)) continue;

            update.removedNodes.append(placement.uuid);
            reverse.nodePlacements.append(placement);

            KisNodeSP removedNode = m_d->nodes.value(placement.uuid).node;
            if (removedNode) {
                change.reverseNodes.append(removedNode);
            }
        }

        update.hasStructure = !update.nodePlacements.isEmpty() || !update.removedNodes.isEmpty();
        reverse.hasStructure = !reverse.nodePlacements.isEmpty() || !reverse.removedNodes.isEmpty();
    }
    m_d->structure = structure;
    m_d->unsentPlacements.clear();

    QSet<QUuid> existingNodes;

    Q_FOREACH (KisNodeSP node, KisCollaborationUtils::synchronizedNodes(m_d->image()->root())) {
        const QUuid uuid = node->uuid();
        existingNodes.insert(uuid);

        auto it = m_d->nodes.find(uuid);

        bool sendWholeNode = it == m_d->nodes.end() || it->node != node;

        if (!sendWholeNode && (checkContent || m_d->shapesRerendered(&*it, node))) {
            sendWholeNode = KisCollaborationUtils::nodeFingerprint(node) != it->fingerprint;
        }

        if (!sendWholeNode) {
            // a frame was added, removed or converted into another color space
            KisPaintDeviceSP device = KisCollaborationUtils::synchronizedDevice(node);
            const QMap<int, int> frames = device ? KisCollaborationUtils::deviceFrames(device) : QMap<int, int>();
            sendWholeNode = frames.keys() != it->frames.keys();

            for (auto frame = frames.constBegin(); !sendWholeNode && frame != frames.constEnd(); ++frame) {
                sendWholeNode = frameDataManager(device, frame.value())->pixelSize() !=
                    it->frames[frame.key()].dataManager->pixelSize();
            }
        }

        if (sendWholeNode) {
            change.forwardNodes.append(node);
            change.touchesSynchronizedState = true;

            // a new node is removed by the reverse structure
            if (it != m_d->nodes.end()) {
                if (it->node != node) {
                    change.reverseNodes.append(it->node);
                } else if (!it->content.isEmpty()) {
                    KisCollaborationUpdate::NodeContent content;
                    content.uuid = uuid;
                    content.data = it->content;
                    content.keepCurrentPixels = true;
                    reverse.nodeContents.append(content);
                }
            }

            const QByteArray oldContent =
                it != m_d->nodes.end() && it->node == node ? it->content : QByteArray();
            m_d->nodes.insert(uuid, m_d->createNodeState(node));
            m_d->nodes[uuid].content = oldContent;
            continue;
        }

        const QVariantMap properties = KisCollaborationUtils::nodeProperties(node);
        QVariantMap changedProperties;
        QVariantMap oldProperties;
        for (auto prop = properties.constBegin(); prop != properties.constEnd(); ++prop) {
            if (it->properties.value(prop.key()) != prop.value()) {
                changedProperties.insert(prop.key(), prop.value());
                oldProperties.insert(prop.key(), it->properties.value(prop.key()));
            }
        }
        if (!changedProperties.isEmpty()) {
            KisCollaborationUpdate::NodeProperties nodeProperties;
            nodeProperties.uuid = uuid;
            nodeProperties.properties = changedProperties;
            update.nodeProperties.append(nodeProperties);

            nodeProperties.properties = oldProperties;
            reverse.nodeProperties.append(nodeProperties);
        }
        it->properties = properties;

        m_d->captureDeviceChanges(node, &*it, &change);
    }

    for (auto it = m_d->nodes.begin(); it != m_d->nodes.end();) {
        if (existingNodes.contains(it.key())) {
            ++it;
        } else {
            it = m_d->nodes.erase(it);
        }
    }

    if (!update.isEmpty()) {
        change.touchesSynchronizedState = true;
    }

    return change;
}

void KisCollaborationSynchronizer::saveNodes(KisCollaborationChange *change)
{
    QSet<QUuid> unsentNodes;

    Q_FOREACH (KisNodeSP node, change->forwardNodes) {
        const QUuid uuid = node->uuid();

        // the children of a node that could not be sent are sent with it
        if (hasAncestorIn(node, unsentNodes)) {
            m_d->nodes.remove(uuid);
            m_d->unsentPlacements.insert(uuid);
            continue;
        }

        KisCollaborationUpdate::NodeContent content;
        content.uuid = uuid;
        content.data = KisCollaborationUtils::serializeNode(node, m_d->image(), m_d->workDocument.data());

        if (content.data.isEmpty()) {
            qWarning() << "KisCollaborationSynchronizer: failed to save" << node->name() << "for the other users";

            if (++m_d->saveFailures[uuid] < MaxSaveAttempts) {
                /**
                 * The others may miss the node and its place in the
                 * layer stack now, both are sent again with the next
                 * update together with the children of the node
                 */
                unsentNodes.insert(uuid);
                m_d->nodes.remove(uuid);
                m_d->unsentPlacements.insert(uuid);
                continue;
            }

            // the node is not tried again until it changes
            m_d->saveFailures.remove(uuid);
            m_d->failedNodes.append(node->name());
            continue;
        }

        m_d->saveFailures.remove(uuid);
        change->forward.nodeContents.append(content);

        auto it = m_d->nodes.find(uuid);
        if (it != m_d->nodes.end() && it->node == node) {
            it->content = content.data;
        }
    }

    // the old versions of the replaced and removed nodes
    Q_FOREACH (KisNodeSP node, change->reverseNodes) {
        KisCollaborationUpdate::NodeContent content;
        content.uuid = node->uuid();
        content.data = KisCollaborationUtils::serializeNode(node, m_d->image(), m_d->workDocument.data());

        if (!content.data.isEmpty()) {
            change->reverse.nodeContents.append(content);
        }
    }

    change->forwardNodes.clear();
    change->reverseNodes.clear();
}

void KisCollaborationSynchronizer::addStructureSnapshot(KisCollaborationUpdate *update) const
{
    update->hasStructure = true;
    update->structureIsSnapshot = true;
    update->nodePlacements = m_d->structure;
    update->removedNodes.clear();
}

void KisCollaborationSynchronizer::Private::executeCommand(KisCommandUtils::CompositeCommand *parent,
                                                           KUndo2Command *command)
{
    command->redo();
    parent->addCommand(command);
    executedCommands++;
}

void KisCollaborationSynchronizer::Private::applyImageProperties(QVariantMap properties,
                                                                 bool skipPending,
                                                                 KisCommandUtils::CompositeCommand *command,
                                                                 const KoColorSpace **newColorSpace,
                                                                 KisGuidesConfig *newGuides,
                                                                 bool *guidesChanged)
{
    KisImageSP image = this->image();

    if (skipPending) {
        Q_FOREACH (const QString &key, pendingImageProperties.keys()) {
            properties.remove(key);
        }
    }

    if (properties.contains("width") || properties.contains("height")) {
        const QSize size(properties.value("width", image->width()).toInt(),
                         properties.value("height", image->height()).toInt());

        if (size != image->size() && !size.isEmpty()) {
            executeCommand(command, new KisImageResizeCommand(image, size));
        }
    }

    if (properties.contains("xRes") || properties.contains("yRes")) {
        const qreal xRes = properties.value("xRes", image->xRes()).toReal();
        const qreal yRes = properties.value("yRes", image->yRes()).toReal();

        if (xRes > 0 && yRes > 0) {
            executeCommand(command, new KisImageSetResolutionCommand(image, xRes, yRes));
        }
    }

    if (properties.contains("framerate") || properties.contains("startFrame") || properties.contains("endFrame")) {
        KisImageAnimationInterface *animation = image->animationInterface();

        KisImageAnimSettingCommand::Settings settings;
        settings.FPS = properties.value("framerate", animation->framerate()).toInt();
        settings.startFrame = properties.value("startFrame", animation->documentPlaybackRange().start()).toInt();
        settings.endFrame = properties.value("endFrame", animation->documentPlaybackRange().end()).toInt();

        executeCommand(command, new KisImageAnimSettingCommand(animation, settings));
    }

    if (properties.contains("colorSpace")) {
        const QStringList colorSpace = properties["colorSpace"].toStringList();
        if (colorSpace.size() == 3) {
            *newColorSpace = KoColorSpaceRegistry::instance()->colorSpace(colorSpace[0], colorSpace[1], colorSpace[2]);
        }
    }

    if (properties.contains("horizontalGuides")) {
        QList<qreal> lines;
        Q_FOREACH (const QVariant &position, properties["horizontalGuides"].toList()) {
            lines.append(position.toReal());
        }
        newGuides->setHorizontalGuideLines(lines);
        *guidesChanged = true;
    }

    if (properties.contains("verticalGuides")) {
        QList<qreal> lines;
        Q_FOREACH (const QVariant &position, properties["verticalGuides"].toList()) {
            lines.append(position.toReal());
        }
        newGuides->setVerticalGuideLines(lines);
        *guidesChanged = true;
    }
}

void KisCollaborationSynchronizer::Private::linkCloneSource(KisNodeSP node,
                                                           const QHash<QUuid, KisNodeSP> &receivedNodes,
                                                           const QHash<QUuid, KisNodeSP> &nodes) const
{
    KisCloneLayer *cloneLayer = qobject_cast<KisCloneLayer*>(node.data());
    if (!cloneLayer) return;

    // the received version of the source replaces the current one
    const QUuid sourceUuid = cloneLayer->copyFromInfo().uuid();
    KisNodeSP source = receivedNodes.value(sourceUuid);
    if (!source) {
        source = nodes.value(sourceUuid, detachedNodes.value(sourceUuid));
    }

    KisLayerSP sourceLayer = qobject_cast<KisLayer*>(source.data());
    if (sourceLayer) {
        cloneLayer->setCopyFrom(sourceLayer);
    }
}

void KisCollaborationSynchronizer::Private::replaceNode(KisNodeSP oldNode,
                                                       KisNodeSP newNode,
                                                       KisCommandUtils::CompositeCommand *command)
{
    KisImageSP image = this->image();

    // the new version stays active if the user has been working on the old one
    KisDummiesFacadeBase *dummiesFacade = dynamic_cast<KisDummiesFacadeBase*>(document->shapeController());
    const bool oldNodeIsActive = dummiesFacade && dummiesFacade->lastActivatedNode() == oldNode;

    KisImageLayerAddCommand::Flags flags =
        KisImageLayerAddCommand::DoRedoUpdates | KisImageLayerAddCommand::DoUndoUpdates;
    if (!oldNodeIsActive) {
        flags |= KisImageLayerAddCommand::DontActivateOnAddition;
    }

    executeCommand(command, new KisImageLayerAddCommand(image, newNode, oldNode->parent(), oldNode, flags));

    KisNodeSP above;
    KisNodeSP child = oldNode->firstChild();
    while (child) {
        KisNodeSP next = child->nextSibling();
        executeCommand(command, new KisCollaborationMoveNodeCommand(image, child, newNode, above));
        above = child;
        child = next;
    }

    KisLayer *oldLayer = qobject_cast<KisLayer*>(oldNode.data());
    KisLayerSP newLayer = qobject_cast<KisLayer*>(newNode.data());
    if (oldLayer && newLayer && oldLayer->hasClones()) {
        QList<KisCloneLayerSP> clones;
        Q_FOREACH (KisCloneLayerWSP clone, oldLayer->registeredClones()) {
            KisCloneLayerSP strongClone = clone.toStrongRef();
            if (strongClone) {
                clones.append(strongClone);
            }
        }
        executeCommand(command, new KisChangeCloneLayersCommand(clones, newLayer));
    }

    executeCommand(command, new KisImageLayerRemoveCommand(image, oldNode));
}

void KisCollaborationSynchronizer::Private::applyStructure(const KisCollaborationUpdate &update,
                                                          QHash<QUuid, KisNodeSP> *nodes,
                                                          QSet<QUuid> *touchedNodes,
                                                          KisCommandUtils::CompositeCommand *command)
{
    KisImageSP image = this->image();

    /**
     * The snapshot does not contain our own changes yet, they will be
     * confirmed with a newer one. Until then only the nodes added by the
     * others are placed, so that their next changes could be applied.
     */
    const bool onlyAddNodes = update.structureIsSnapshot && pendingStructure;

    QSet<QUuid> removedNodes;

    if (onlyAddNodes) {
        // nothing is removed or moved
    } else if (update.structureIsSnapshot) {
        removedNodes = QSet<QUuid>(nodes->keyBegin(), nodes->keyEnd());
        Q_FOREACH (const KisCollaborationUpdate::NodePlacement &placement, update.nodePlacements) {
            removedNodes.remove(placement.uuid);
        }
    } else {
        removedNodes = QSet<QUuid>(update.removedNodes.begin(), update.removedNodes.end());
    }

    Q_FOREACH (const KisCollaborationUpdate::NodePlacement &placement, update.nodePlacements) {
        KisNodeSP node = nodes->value(placement.uuid, detachedNodes.value(placement.uuid));
        if (!node || (onlyAddNodes && node->parent())) continue;

        KisNodeSP parent = placement.parent.isNull() ? image->root() : nodes->value(placement.parent);
        if (!parent || parent == node || isAncestor(node, parent)) continue;
        if (node->parent() != parent && !parent->allowAsChild(node)) continue;

        KisNodeSP above = placement.above.isNull() ? KisNodeSP() : nodes->value(placement.above);
        if (above && (above == node || above->parent() != parent)) {
            above = topSynchronizedChild(parent, node);
        }

        if (!node->parent()) {
            // the nodes added by other users should not steal the active node
            executeCommand(command, new KisImageLayerAddCommand(image, node, parent, above,
                                                                KisImageLayerAddCommand::DoRedoUpdates |
                                                                KisImageLayerAddCommand::DoUndoUpdates |
                                                                KisImageLayerAddCommand::DontActivateOnAddition));
            nodes->insert(placement.uuid, node);
            detachedNodes.remove(placement.uuid);
            touchedNodes->insert(placement.uuid);
        } else if (node->parent() != parent ||
                   KisCollaborationUtils::synchronizedSiblingBelow(node) != above) {

            executeCommand(command, new KisCollaborationMoveNodeCommand(image, node, parent, above));
        }
    }

    Q_FOREACH (const QUuid &uuid, removedNodes) {
        KisNodeSP node = nodes->value(uuid);
        if (!node || !node->parent()) continue;

        bool ancestorIsRemoved = false;
        for (KisNodeSP parent = node->parent(); parent; parent = parent->parent()) {
            if (removedNodes.contains(parent->uuid())) {
                ancestorIsRemoved = true;
                break;
            }
        }

        if (!ancestorIsRemoved) {
            executeCommand(command, new KisImageLayerRemoveCommand(image, node));
        }
        touchedNodes->insert(uuid);
    }

    // the nodes that could not be placed yet wait for the confirmed snapshot
    if (!onlyAddNodes) {
        detachedNodes.clear();
    }
}

void KisCollaborationSynchronizer::Private::applyNodeProperties(KisNodeSP node,
                                                               QVariantMap properties,
                                                               bool skipPending,
                                                               KisCommandUtils::CompositeCommand *command)
{
    if (skipPending) {
        if (pendingContents.contains(node->uuid())) return;

        Q_FOREACH (const QString &key, properties.keys()) {
            if (pendingProperties.contains(PropertyKey(node->uuid(), key))) {
                properties.remove(key);
            }
        }
    }

    if (properties.isEmpty()) return;

    executeCommand(command, new KisCollaborationNodePropertiesCommand(node, properties));
}

void KisCollaborationSynchronizer::Private::applyDeviceTiles(KisNodeSP node,
                                                            KisCollaborationUpdate::DeviceTiles tiles,
                                                            bool skipPending,
                                                            KisCommandUtils::CompositeCommand *command)
{
    KisPaintDeviceSP device = KisCollaborationUtils::synchronizedDevice(node);
    if (!device) return;

    int frameId = -1;
    KisRasterKeyframeChannel *channel = device->keyframeChannel();

    if (tiles.frameTime >= 0) {
        if (!channel) return;

        KisRasterKeyframeSP keyframe = channel->keyframeAt<KisRasterKeyframe>(tiles.frameTime);
        if (!keyframe) return;

        frameId = keyframe->frameID();
    } else if (channel) {
        return;
    }

    KisDataManagerSP dataManager = frameDataManager(device, frameId);

    if (skipPending) {
        if (pendingContents.contains(node->uuid())) return;

        if (pendingDevices.contains(DeviceKey(node->uuid(), tiles.frameTime))) {
            tiles.offset = frameOffset(device, frameId);
            tiles.defaultPixel = defaultPixelBytes(dataManager);
        }

        /**
         * The host applies our pending changes after this update, so they
         * are applied again on top of it
         */
        QVector<KisCollaborationUpdate::Tile> mergedTiles;

        Q_FOREACH (const KisCollaborationUpdate::Tile &tile, tiles.tiles) {
            mergedTiles.append(tile);

            Q_FOREACH (const PendingTile &pending, pendingTiles.value({node->uuid(), tiles.frameTime, tile.col, tile.row})) {
                KisCollaborationUpdate::Tile pendingTile;
                pendingTile.col = tile.col;
                pendingTile.row = tile.row;
                pendingTile.data = pending.data;
                pendingTile.mask = pending.mask;
                mergedTiles.append(pendingTile);
            }
        }

        tiles.tiles = mergedTiles;
    }

    const bool offsetChanged = frameId >= 0 && tiles.offset != frameOffset(device, frameId);
    const bool defaultPixelChanged = tiles.defaultPixel != defaultPixelBytes(dataManager);

    if (tiles.tiles.isEmpty() && !offsetChanged && !defaultPixelChanged) return;

    executeCommand(command, new KisCollaborationTilesCommand(node, device, frameId, tiles));
}

void KisCollaborationSynchronizer::Private::reapplyPendingChanges(KisNodeSP node,
                                                                 KisCommandUtils::CompositeCommand *command)
{
    const QUuid uuid = node->uuid();

    QVariantMap properties;
    for (auto it = pendingProperties.constBegin(); it != pendingProperties.constEnd(); ++it) {
        if (it.key().first == uuid) {
            properties.insert(it.key().second, it.value().value);
        }
    }
    applyNodeProperties(node, properties, false, command);

    QMap<int, KisCollaborationUpdate::DeviceTiles> devices;

    for (auto it = pendingDevices.constBegin(); it != pendingDevices.constEnd(); ++it) {
        if (it.key().first != uuid) continue;

        KisCollaborationUpdate::DeviceTiles &tiles = devices[it.key().second];
        tiles.uuid = uuid;
        tiles.frameTime = it.key().second;
        tiles.offset = it.value().offset;
        tiles.defaultPixel = it.value().defaultPixel;
    }

    for (auto it = pendingTiles.constBegin(); it != pendingTiles.constEnd(); ++it) {
        if (it.key().uuid != uuid) continue;

        if (!devices.contains(it.key().frameTime)) {
            KisPaintDeviceSP device = KisCollaborationUtils::synchronizedDevice(node);
            if (!device) continue;

            const int frameId = KisCollaborationUtils::deviceFrames(device).value(it.key().frameTime, -2);
            if (frameId == -2) continue;

            KisCollaborationUpdate::DeviceTiles &tiles = devices[it.key().frameTime];
            tiles.uuid = uuid;
            tiles.frameTime = it.key().frameTime;
            tiles.offset = frameOffset(device, frameId);
            tiles.defaultPixel = defaultPixelBytes(frameDataManager(device, frameId));
        }

        Q_FOREACH (const PendingTile &pending, it.value()) {
            KisCollaborationUpdate::Tile tile;
            tile.col = it.key().col;
            tile.row = it.key().row;
            tile.data = pending.data;
            tile.mask = pending.mask;
            devices[it.key().frameTime].tiles.append(tile);
        }
    }

    Q_FOREACH (const KisCollaborationUpdate::DeviceTiles &tiles, devices) {
        applyDeviceTiles(node, tiles, false, command);
    }
}

void KisCollaborationSynchronizer::applyUpdate(const KisCollaborationUpdate &update, UpdateSource source)
{
    KisImageSP image = m_d->image();
    const bool isRemote = source == RemoteUpdate;

    /**
     * The commands are only executed: the changes of the others are not added
     * to the undo history of the local user, and the undo of a local change
     * is already in it
     */
    QScopedPointer<KisCommandUtils::CompositeCommand> command(new KisCommandUtils::CompositeCommand());

    QHash<QUuid, KisNodeSP> nodes = m_d->nodesByUuid();
    QSet<QUuid> touchedNodes;
    m_d->executedCommands = 0;

    const KoColorSpace *newColorSpace = nullptr;
    KisGuidesConfig newGuides = m_d->document->guidesConfig();
    bool guidesChanged = false;

    m_d->applyImageProperties(update.imageProperties, isRemote, command.data(),
                              &newColorSpace, &newGuides, &guidesChanged);

    // all the nodes are loaded first, a clone layer may come with its source
    QHash<QUuid, KisNodeSP> receivedNodes;
    QHash<QUuid, QByteArray> receivedContents;

    Q_FOREACH (const KisCollaborationUpdate::NodeContent &content, update.nodeContents) {
        if (isRemote && m_d->pendingContents.contains(content.uuid)) continue;

        KisNodeSP node = KisCollaborationUtils::deserializeNode(content.data,
                                                               content.uuid,
                                                               m_d->document->shapeController(),
                                                               m_d->workDocument.data());
        if (node) {
            receivedNodes.insert(content.uuid, node);
            receivedContents.insert(content.uuid, content.data);
        }
    }

    Q_FOREACH (KisNodeSP node, receivedNodes) {
        m_d->linkCloneSource(node, receivedNodes, nodes);
    }

    Q_FOREACH (const KisCollaborationUpdate::NodeContent &content, update.nodeContents) {
        KisNodeSP node = receivedNodes.value(content.uuid);
        if (!node) continue;

        KisNodeSP oldNode = nodes.value(content.uuid);
        if (oldNode) {
            if (oldNode->parent() && oldNode->parent()->allowAsChild(node)) {
                if (content.keepCurrentPixels) {
                    copyPixels(oldNode, node);
                }

                m_d->replaceNode(oldNode, node, command.data());
                nodes.insert(content.uuid, node);
                touchedNodes.insert(content.uuid);

                if (isRemote) {
                    m_d->reapplyPendingChanges(node, command.data());
                }
            }
        } else {
            m_d->detachedNodes.insert(content.uuid, node);
        }
    }

    if (update.hasStructure) {
        m_d->applyStructure(update, &nodes, &touchedNodes, command.data());
    }

    Q_FOREACH (const KisCollaborationUpdate::NodeProperties &properties, update.nodeProperties) {
        KisNodeSP node = nodes.value(properties.uuid);
        if (!node || !node->parent()) continue;

        m_d->applyNodeProperties(node, properties.properties, isRemote, command.data());
        touchedNodes.insert(properties.uuid);
    }

    Q_FOREACH (const KisCollaborationUpdate::DeviceTiles &tiles, update.devices) {
        KisNodeSP node = nodes.value(tiles.uuid);
        if (!node || !node->parent()) continue;

        m_d->applyDeviceTiles(node, tiles, isRemote, command.data());
        touchedNodes.insert(tiles.uuid);
    }

    if (guidesChanged && !newGuides.hasSamePositionAs(m_d->document->guidesConfig())) {
        m_d->document->setGuidesConfig(newGuides);
    }

    if (newColorSpace && !(*newColorSpace == *image->colorSpace())) {
        image->convertImageProjectionColorSpace(newColorSpace);
    }

    // a local change becomes a part of the synchronized state when it is captured
    if (!isRemote) return;

    m_d->imageProperties = m_d->readImageProperties();

    if (newColorSpace) {
        m_d->imageProperties["colorSpace"] = update.imageProperties["colorSpace"];
    }

    m_d->structure = m_d->readStructure();

    const QHash<QUuid, KisNodeSP> currentNodes = m_d->nodesByUuid();
    Q_FOREACH (const QUuid &uuid, touchedNodes) {
        KisNodeSP node = currentNodes.value(uuid);
        if (node) {
            m_d->refreshNodeState(node, receivedNodes.value(uuid) == node ? receivedContents.value(uuid) : QByteArray());
        } else {
            m_d->nodes.remove(uuid);
        }
    }
}

void KisCollaborationSynchronizer::addPendingUpdate(const KisCollaborationUpdate &update, quint32 sequence)
{
    Q_FOREACH (const QString &key, update.imageProperties.keys()) {
        m_d->pendingImageProperties.insert(key, sequence);
    }

    Q_FOREACH (const KisCollaborationUpdate::NodeContent &content, update.nodeContents) {
        m_d->pendingContents.insert(content.uuid, sequence);
    }

    if (update.hasStructure) {
        m_d->pendingStructure = sequence;
    }

    Q_FOREACH (const KisCollaborationUpdate::NodeProperties &properties, update.nodeProperties) {
        for (auto it = properties.properties.constBegin(); it != properties.properties.constEnd(); ++it) {
            m_d->pendingProperties.insert(PropertyKey(properties.uuid, it.key()), {sequence, it.value()});
        }
    }

    Q_FOREACH (const KisCollaborationUpdate::DeviceTiles &tiles, update.devices) {
        m_d->pendingDevices.insert(DeviceKey(tiles.uuid, tiles.frameTime), {sequence, tiles.offset, tiles.defaultPixel});

        Q_FOREACH (const KisCollaborationUpdate::Tile &tile, tiles.tiles) {
            m_d->pendingTiles[{tiles.uuid, tiles.frameTime, tile.col, tile.row}].append({sequence, tile.data, tile.mask});
        }
    }
}

static quint32 pendingSequence(quint32 sequence)
{
    return sequence;
}

static quint32 pendingSequence(const PendingProperty &property)
{
    return property.sequence;
}

static quint32 pendingSequence(const PendingDevice &device)
{
    return device.sequence;
}


template <typename Hash>
static void removeConfirmed(Hash &hash, quint32 sequence)
{
    for (auto it = hash.begin(); it != hash.end();) {
        if (pendingSequence(it.value()) <= sequence) {
            it = hash.erase(it);
        } else {
            ++it;
        }
    }
}

void KisCollaborationSynchronizer::confirmPendingUpdates(quint32 sequence)
{
    removeConfirmed(m_d->pendingImageProperties, sequence);
    removeConfirmed(m_d->pendingContents, sequence);
    removeConfirmed(m_d->pendingProperties, sequence);
    removeConfirmed(m_d->pendingDevices, sequence);

    for (auto it = m_d->pendingTiles.begin(); it != m_d->pendingTiles.end();) {
        QVector<PendingTile> &updates = it.value();
        while (!updates.isEmpty() && updates.first().sequence <= sequence) {
            updates.removeFirst();
        }

        if (updates.isEmpty()) {
            it = m_d->pendingTiles.erase(it);
        } else {
            ++it;
        }
    }

    if (m_d->pendingStructure <= sequence) {
        m_d->pendingStructure = 0;
    }
}

QStringList KisCollaborationSynchronizer::takeFailedNodes()
{
    const QStringList failedNodes = m_d->failedNodes;
    m_d->failedNodes.clear();
    return failedNodes;
}

bool KisCollaborationSynchronizer::hasPendingUpdates() const
{
    return !m_d->pendingImageProperties.isEmpty() ||
        !m_d->pendingContents.isEmpty() ||
        !m_d->pendingProperties.isEmpty() ||
        !m_d->pendingDevices.isEmpty() ||
        !m_d->pendingTiles.isEmpty() ||
        m_d->pendingStructure;
}
