#include "Tilemap.h"
#include "TilemapStreamer.h"

#include <algorithm>
#include <cstring>
#include <memory>

#include <deki/LogSystem.h>
#include <deki/assets/AssetManager.h>
#include <deki/providers/FileSystem.h>

namespace DekiTiledMap
{

Tilemap::~Tilemap()
{
    delete m_MStreamer;
}

Tilemap* Tilemap::Load(const char* dtilemapPath)
{
    if (!dtilemapPath)
    {
        return nullptr;
    }

    // Through the engine filesystem, never stdio: on a device and in the
    // simulator the path starts with the "S:/" mount, which only IFileSystem
    // resolves.
    Deki::IFileSystem* fs = Deki::FileSystem::GetFileSystemForPath(dtilemapPath);
    if (!fs)
    {
        DEKI_LOG_ERROR("Tilemap::Load: no filesystem provider available");
        return nullptr;
    }

    Deki::IFileSystem::FileHandle f = fs->OpenFile(dtilemapPath, Deki::IFileSystem::OpenMode::ReadBinary);
    if (!f)
    {
        DEKI_LOG_ERROR("Tilemap::Load: cannot open '%s'", dtilemapPath);
        return nullptr;
    }

    DTilemapHeader hdr{};
    if (fs->ReadFile(f, &hdr, sizeof(hdr)) != sizeof(hdr))
    {
        fs->CloseFile(f);
        DEKI_LOG_ERROR("Tilemap::Load: short read on header for '%s'", dtilemapPath);
        return nullptr;
    }
    if (std::memcmp(hdr.magic, "DTM1", 4) != 0 || hdr.version < 1 || hdr.version > 3)
    {
        fs->CloseFile(f);
        DEKI_LOG_ERROR("Tilemap::Load: bad magic/version in '%s'", dtilemapPath);
        return nullptr;
    }
    // Version 2 adds the layer table: how Tiled draws each layer. Version 3
    // the hexagonal maps' side length.
    DTilemapHeaderV2 hdr2{};
    DTilemapHeaderV3 hdr3{};
    if ((hdr.version >= 2 && fs->ReadFile(f, &hdr2, sizeof(hdr2)) != sizeof(hdr2)) ||
        (hdr.version >= 3 && fs->ReadFile(f, &hdr3, sizeof(hdr3)) != sizeof(hdr3)))
    {
        fs->CloseFile(f);
        DEKI_LOG_ERROR("Tilemap::Load: short read on header for '%s'", dtilemapPath);
        return nullptr;
    }
    if (hdr.version < 3)
    {
        hdr.flags &= ~(kTilemapStaggered | kTilemapHexagonal | kTilemapStaggerX | kTilemapStaggerEven);
    }

    // Chunk sides come from the file too, so check them. Zero would divide by
    // zero in the collider (a panic on Xtensa); a huge one would wrap the
    // streamer's buffer size on 32 bits and its fill loop would overrun.
    if (hdr.chunkWidth == 0 || hdr.chunkHeight == 0 || hdr.chunkWidth > 1024 || hdr.chunkHeight > 1024)
    {
        fs->CloseFile(f);
        DEKI_LOG_ERROR("Tilemap::Load: '%s' has chunks of %ux%u tiles; 1 to 1024 each are supported", dtilemapPath,
                       static_cast<unsigned>(hdr.chunkWidth), static_cast<unsigned>(hdr.chunkHeight));
        return nullptr;
    }

    // Every count and offset below comes from the file, so each table is
    // checked against the file's size first, in 64 bits. Otherwise a corrupt
    // map could overflow the object table (per-layer counts wrapping their
    // uint32 sum), or a huge count could make resize() abort on the device.
    const long fileSizeL = fs->GetFileSize(f);
    const uint64_t fileBytes = fileSizeL > 0 ? static_cast<uint64_t>(fileSizeL) : 0;
    auto inFile = [fileBytes](uint64_t offset, uint64_t count, uint64_t elem)
    { return offset <= fileBytes && count <= (fileBytes - offset) / elem; };
    if (!inFile(hdr.chunkIndexOffset, hdr.chunkIndexCount, sizeof(ChunkIndexEntry)) ||
        !inFile(hdr.tilesetTableOffset, hdr.tilesetCount, sizeof(TilesetRef)) ||
        !inFile(hdr.objectLayerOffset, hdr.objectLayerCount, sizeof(DObjectLayer)) ||
        !inFile(hdr2.layerTableOffset, hdr2.layerTableCount, sizeof(DLayerLook)))
    {
        fs->CloseFile(f);
        DEKI_LOG_ERROR("Tilemap::Load: '%s' is damaged (a table runs past the end of the file)", dtilemapPath);
        return nullptr;
    }

    // The constructor is private, so make_unique cannot reach it.
    std::unique_ptr<Tilemap> tm(new Tilemap());
    tm->m_MHeader = hdr;
    tm->m_AbsolutePath = dtilemapPath;
    if (tm->IsStaggered())
    {
        // Tiled's HexagonalRenderer::RenderParams.
        StaggerGrid& g = tm->m_Stagger;
        g.staggerX = (hdr.flags & kTilemapStaggerX) != 0;
        g.staggerEven = (hdr.flags & kTilemapStaggerEven) != 0;
        g.tileWidth = hdr.tileWidth & ~1;
        g.tileHeight = hdr.tileHeight & ~1;
        if (tm->IsHexagonal())
        {
            const int32_t side = static_cast<int32_t>(std::min<uint32_t>(hdr3.hexSideLength, 0xFFFFu));
            (g.staggerX ? g.sideLengthX : g.sideLengthY) = side;
        }
        g.sideOffsetX = (g.tileWidth - g.sideLengthX) / 2;
        g.sideOffsetY = (g.tileHeight - g.sideLengthY) / 2;
        g.columnWidth = g.sideOffsetX + g.sideLengthX;
        g.rowHeight = g.sideOffsetY + g.sideLengthY;
        // As Tiled: no gaps between tiles.
        g.tileWidth = g.columnWidth + g.sideOffsetX;
        g.tileHeight = g.rowHeight + g.sideOffsetY;
        if (g.columnWidth <= 0 || g.rowHeight <= 0)
        {
            fs->CloseFile(f);
            DEKI_LOG_ERROR("Tilemap::Load: '%s' has a Hex Side Length as long as its tiles", dtilemapPath);
            return nullptr;
        }
    }
    auto fail = [&](const char* what) -> Tilemap*
    {
        fs->CloseFile(f);
        DEKI_LOG_ERROR("Tilemap::Load: '%s' is damaged (%s)", dtilemapPath, what);
        return nullptr;
    };
    auto readAt = [&](uint64_t offset, void* into, uint64_t bytes)
    {
        fs->SeekFile(f, static_cast<long>(offset), Deki::IFileSystem::SeekOrigin::Begin);
        return fs->ReadFile(f, into, static_cast<size_t>(bytes)) == static_cast<size_t>(bytes);
    };

    if (hdr.chunkIndexCount > 0)
    {
        tm->m_MIndex.resize(hdr.chunkIndexCount);
        if (!readAt(hdr.chunkIndexOffset, tm->m_MIndex.data(), uint64_t(sizeof(ChunkIndexEntry)) * hdr.chunkIndexCount))
        {
            return fail("short chunk index");
        }

        // Sorted by (layerIndex, chunkY, chunkX) so the streamer and queries
        // can binary-search. Already-sorted bakes stay as they are.
        std::sort(tm->m_MIndex.begin(), tm->m_MIndex.end(),
                  [](const ChunkIndexEntry& a, const ChunkIndexEntry& b)
                  {
                      if (a.layerIndex != b.layerIndex)
                      {
                          return a.layerIndex < b.layerIndex;
                      }
                      if (a.chunkY != b.chunkY)
                      {
                          return a.chunkY < b.chunkY;
                      }
                      return a.chunkX < b.chunkX;
                  });
    }

    if (hdr.tilesetCount > 0)
    {
        tm->m_MTilesets.resize(hdr.tilesetCount);
        if (!readAt(hdr.tilesetTableOffset, tm->m_MTilesets.data(), uint64_t(sizeof(TilesetRef)) * hdr.tilesetCount))
        {
            return fail("short tileset table");
        }

        // Sorted by firstGid so ResolveTilesetWithIndex can binary-search. The
        // baker writes them in order, but the lookup must not depend on it.
        std::sort(tm->m_MTilesets.begin(), tm->m_MTilesets.end(),
                  [](const TilesetRef& a, const TilesetRef& b) { return a.firstGid < b.firstGid; });
    }

    for (const ChunkIndexEntry& e : tm->m_MIndex)
    {
        if ((e.flags & ChunkFlagLayerHidden) != 0 && e.layerIndex < 32)
        {
            tm->m_HiddenLayerMask |= 1u << e.layerIndex;
        }
    }

    if (hdr2.layerTableCount > 0)
    {
        tm->m_Layers.resize(hdr2.layerTableCount);
        if (!readAt(hdr2.layerTableOffset, tm->m_Layers.data(), uint64_t(sizeof(DLayerLook)) * hdr2.layerTableCount))
        {
            return fail("short layer table");
        }
        for (DLayerLook& look : tm->m_Layers)
        {
            look.imageGuid[sizeof(look.imageGuid) - 1] = '\0';
        }
    }
    tm->m_ParallaxOriginX = hdr2.parallaxOriginX;
    tm->m_ParallaxOriginY = hdr2.parallaxOriginY;

    if (hdr.objectLayerCount > 0)
    {
        tm->m_ObjectLayers.resize(hdr.objectLayerCount);
        if (!readAt(hdr.objectLayerOffset, tm->m_ObjectLayers.data(),
                    uint64_t(sizeof(DObjectLayer)) * hdr.objectLayerCount))
        {
            return fail("short object layer table");
        }

        // Each layer's objects, read from its own offset. The baker writes
        // them one after another, but this does not rely on it.
        uint64_t total = 0;
        for (const auto& l : tm->m_ObjectLayers)
        {
            if (!inFile(l.objectOffset, l.objectCount, sizeof(DTilemapObject)))
            {
                return fail("an object layer runs past the end of the file");
            }
            total += l.objectCount;
        }
        if (total > fileBytes / sizeof(DTilemapObject))
        {
            return fail("more objects than the file can hold");
        }
        if (total > 0)
        {
            tm->m_MObjects.resize(static_cast<size_t>(total));
            size_t cursor = 0;
            for (const auto& l : tm->m_ObjectLayers)
            {
                if (l.objectCount == 0)
                {
                    continue;
                }
                if (!readAt(l.objectOffset, tm->m_MObjects.data() + cursor,
                            uint64_t(sizeof(DTilemapObject)) * l.objectCount))
                {
                    return fail("short object table");
                }
                // Before version 3, positions and sizes were whole pixels.
                if (hdr.version < 3)
                {
                    for (uint32_t i = 0; i < l.objectCount; ++i)
                    {
                        DTilemapObject& o = tm->m_MObjects[cursor + i];
                        float* fields[] = { &o.x, &o.y, &o.width, &o.height };
                        for (float* field : fields)
                        {
                            int32_t whole = 0;
                            std::memcpy(&whole, field, sizeof(whole));
                            *field = static_cast<float>(whole);
                        }
                    }
                }
                cursor += l.objectCount;
            }
        }
    }

    // The per-object pools: polygon points, properties, and the string pool
    // their names and values point into. Object properties (the spawner's
    // scene_guid among them) are read from these. A damaged pool is dropped
    // rather than failing the map, since the tiles do not need it.
    uint64_t pointOffset = 0, pointCount = 0, propOffset = 0, propCount = 0, stringOffset = fileBytes;
    if (hdr.flags & kTilemapHasPools)
    {
        pointOffset = hdr.pointPoolOffset;
        pointCount = hdr.pointPoolCount;
        propOffset = hdr.propertyTableOffset;
        propCount = hdr.propertyCount;
        stringOffset = hdr.stringPoolOffset;
    }

    if (pointCount > 0 && inFile(pointOffset, pointCount, 2 * sizeof(int32_t)))
    {
        tm->m_PolygonPoints.resize(static_cast<size_t>(pointCount * 2));
        if (!readAt(pointOffset, tm->m_PolygonPoints.data(), pointCount * 2 * sizeof(int32_t)))
        {
            tm->m_PolygonPoints.clear();
        }
    }
    if (propCount > 0 && inFile(propOffset, propCount, sizeof(DTilemapProperty)))
    {
        tm->m_MProperties.resize(static_cast<size_t>(propCount));
        if (!readAt(propOffset, tm->m_MProperties.data(), propCount * sizeof(DTilemapProperty)))
        {
            tm->m_MProperties.clear();
        }
    }
    if (!tm->m_MProperties.empty() && stringOffset < fileBytes)
    {
        const uint64_t stringBytes = fileBytes - stringOffset;
        tm->m_StringPool.resize(static_cast<size_t>(stringBytes));
        if (!readAt(stringOffset, tm->m_StringPool.data(), stringBytes))
        {
            tm->m_StringPool.clear();
        }
    }
    if (propCount > 0 && tm->m_MProperties.size() < propCount)
    {
        DEKI_LOG_WARNING("Tilemap::Load: '%s' has damaged object properties; the objects load without them",
                         dtilemapPath);
    }

    fs->CloseFile(f);

    // The streamer keeps its own handle for chunk reads, on the same
    // filesystem this function read the header with.
    tm->m_MStreamer = new TilemapStreamer(fs, dtilemapPath, tm->m_MHeader, tm->m_MIndex.data(), tm->m_MIndex.size());

    // Both depend only on the data just loaded, and the render pass reads them
    // every frame, so they are worked out once here.
    tm->m_HasOrigin = tm->ComputeOrigin(tm->m_OriginX, tm->m_OriginY);
    tm->m_HasBounds = tm->ComputeAuthoredBounds(tm->m_BoundsMinX, tm->m_BoundsMinY, tm->m_BoundsW, tm->m_BoundsH);
    return tm.release();
}

const TilesetRef* Tilemap::ResolveTileset(uint32_t gid, uint32_t& outLocalId) const
{
    size_t unused = 0;
    return ResolveTilesetWithIndex(gid, outLocalId, unused);
}

const TilesetRef* Tilemap::ResolveTilesetWithIndex(uint32_t gid, uint32_t& outLocalId, size_t& outIndex) const
{
    const uint32_t idx = gid & kGidIndexMask;
    if (idx == 0)
    {
        return nullptr;
    }

    // m_MTilesets is sorted by firstGid (see Load), so the match is the last
    // entry with firstGid <= idx, which is upper_bound - 1.
    auto it = std::upper_bound(m_MTilesets.begin(), m_MTilesets.end(), idx,
                               [](uint32_t v, const TilesetRef& t) { return v < t.firstGid; });
    if (it == m_MTilesets.begin())
    {
        return nullptr;
    }
    --it;
    outLocalId = idx - it->firstGid;
    outIndex = static_cast<size_t>(it - m_MTilesets.begin());
    return &(*it);
}

void Tilemap::QueryVisibleChunks(int32_t layerIdx, int32_t chunkMinX, int32_t chunkMinY, int32_t chunkMaxX,
                                 int32_t chunkMaxY, std::vector<ChunkIndexEntry>& out) const
{
    out.clear();
    if (m_MIndex.empty() || chunkMinX > chunkMaxX || chunkMinY > chunkMaxY)
    {
        return;
    }

    // The index is sorted by (layerIndex, chunkY, chunkX). Two binary searches
    // bracket the layer and Y range, then the (usually small) slice between is
    // walked and filtered by X.
    const auto cmpLess = [](const ChunkIndexEntry& e, std::pair<int32_t, int32_t> key)
    {
        if (static_cast<int32_t>(e.layerIndex) != key.first)
        {
            return static_cast<int32_t>(e.layerIndex) < key.first;
        }
        return e.chunkY < key.second;
    };

    auto lo = std::lower_bound(m_MIndex.begin(), m_MIndex.end(), std::make_pair(layerIdx, chunkMinY), cmpLess);
    auto hi = std::lower_bound(m_MIndex.begin(), m_MIndex.end(), std::make_pair(layerIdx, chunkMaxY + 1), cmpLess);

    for (auto it = lo; it != hi; ++it)
    {
        if (it->chunkX < chunkMinX || it->chunkX > chunkMaxX)
        {
            continue;
        }
        out.push_back(*it);
    }
}

const DTilemapProperty* Tilemap::ObjectProperties(const DTilemapObject& obj, uint32_t& outCount) const
{
    outCount = 0;
    if (obj.propertyCount == 0 || uint64_t(obj.propertyOffset) + obj.propertyCount > m_MProperties.size())
    {
        return nullptr;
    }
    outCount = obj.propertyCount;
    return &m_MProperties[obj.propertyOffset];
}

uint32_t Tilemap::ObjectLayerOf(const DTilemapObject& obj) const
{
    const size_t at = m_MObjects.empty() ? 0 : static_cast<size_t>(&obj - m_MObjects.data());
    size_t end = 0;
    for (uint32_t i = 0; i < m_ObjectLayers.size(); ++i)
    {
        end += m_ObjectLayers[i].objectCount;
        if (at < end)
        {
            return i;
        }
    }
    return 0;
}

const DLayerLook* Tilemap::FindLayerLook(DLayerKind kind, uint32_t index) const
{
    for (const DLayerLook& look : m_Layers)
    {
        if (look.kind == static_cast<uint8_t>(kind) && look.index == index)
        {
            return &look;
        }
    }
    return nullptr;
}

const DTilemapProperty* Tilemap::FindProperty(const DTilemapObject& obj, const char* name) const
{
    uint32_t count = 0;
    const DTilemapProperty* props = ObjectProperties(obj, count);
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t offset = props[i].nameOffset;
        if (offset < m_StringPool.size() &&
            std::strncmp(m_StringPool.data() + offset, name, m_StringPool.size() - offset) == 0)
        {
            return &props[i];
        }
    }
    return nullptr;
}

void Tilemap::StaggerGrid::TileAt(float x, float y, bool hexagonal, int32_t& outColumn, int32_t& outRow) const
{
    if (tileWidth <= 0 || tileHeight <= 0)
    {
        outColumn = 0;
        outRow = 0;
        return;
    }
    // A tile's neighbours, whose corners reach into its box (Tiled's
    // HexagonalRenderer::topLeft and the rest).
    auto shifted = [this](int32_t i) { return ((i & 1) != 0) != staggerEven; };
    auto neighbour = [&](int32_t column, int32_t row, int dx, int dy)
    {
        // dx, dy: -1 or 1, the corner's side.
        if (!staggerX)
        {
            const bool s = shifted(row);
            outColumn = column + (dx < 0 ? (s ? 0 : -1) : (s ? 1 : 0));
            outRow = row + dy;
        }
        else
        {
            const bool s = shifted(column);
            outColumn = column + dx;
            outRow = row + (dy < 0 ? (s ? 0 : -1) : (s ? 1 : 0));
        }
    };

    if (!hexagonal)
    {
        // Tiled's StaggeredRenderer::screenToTileCoords: the diamond in a
        // grid-aligned box, or one of the four whose corners reach into it.
        if (staggerX)
        {
            x -= staggerEven ? static_cast<float>(sideOffsetX) : 0.0f;
        }
        else
        {
            y -= staggerEven ? static_cast<float>(sideOffsetY) : 0.0f;
        }
        int32_t refX = static_cast<int32_t>(std::floor(x / static_cast<float>(tileWidth)));
        int32_t refY = static_cast<int32_t>(std::floor(y / static_cast<float>(tileHeight)));
        const float relX = x - static_cast<float>(refX * tileWidth);
        const float relY = y - static_cast<float>(refY * tileHeight);
        int32_t& axis = staggerX ? refX : refY;
        axis *= 2;
        if (staggerEven)
        {
            ++axis;
        }
        const float yPos = relX * (static_cast<float>(tileHeight) / static_cast<float>(tileWidth));
        const float side = static_cast<float>(sideOffsetY);
        if (side - yPos > relY)
        {
            neighbour(refX, refY, -1, -1);
        }
        else if (-side + yPos > relY)
        {
            neighbour(refX, refY, 1, -1);
        }
        else if (side + yPos < relY)
        {
            neighbour(refX, refY, -1, 1);
        }
        else if (side * 3 - yPos < relY)
        {
            neighbour(refX, refY, 1, 1);
        }
        else
        {
            outColumn = refX;
            outRow = refY;
        }
        return;
    }

    // Tiled's HexagonalRenderer::screenToTileCoords: the nearest of four
    // centres around a box of two by two tiles.
    if (staggerX)
    {
        x -= static_cast<float>(staggerEven ? tileWidth : sideOffsetX);
    }
    else
    {
        y -= static_cast<float>(staggerEven ? tileHeight : sideOffsetY);
    }
    int32_t refX = static_cast<int32_t>(std::floor(x / static_cast<float>(columnWidth * 2)));
    int32_t refY = static_cast<int32_t>(std::floor(y / static_cast<float>(rowHeight * 2)));
    const float relX = x - static_cast<float>(refX * columnWidth * 2);
    const float relY = y - static_cast<float>(refY * rowHeight * 2);
    int32_t& axis = staggerX ? refX : refY;
    axis *= 2;
    if (staggerEven)
    {
        ++axis;
    }
    float centres[4][2];
    int offsets[4][2];
    if (staggerX)
    {
        const float left = static_cast<float>(sideLengthX / 2);
        const float centreX = left + static_cast<float>(columnWidth);
        const float centreY = static_cast<float>(tileHeight / 2);
        const float cw = static_cast<float>(columnWidth), rh = static_cast<float>(rowHeight);
        const float c[4][2] = { { left, centreY }, { centreX, centreY - rh }, { centreX, centreY + rh },
                                { centreX + cw, centreY } };
        const int o[4][2] = { { 0, 0 }, { 1, -1 }, { 1, 0 }, { 2, 0 } };
        std::memcpy(centres, c, sizeof(c));
        std::memcpy(offsets, o, sizeof(o));
    }
    else
    {
        const float top = static_cast<float>(sideLengthY / 2);
        const float centreX = static_cast<float>(tileWidth / 2);
        const float centreY = top + static_cast<float>(rowHeight);
        const float cw = static_cast<float>(columnWidth), rh = static_cast<float>(rowHeight);
        const float c[4][2] = { { centreX, top }, { centreX - cw, centreY }, { centreX + cw, centreY },
                                { centreX, centreY + rh } };
        const int o[4][2] = { { 0, 0 }, { -1, 1 }, { 0, 1 }, { 0, 2 } };
        std::memcpy(centres, c, sizeof(c));
        std::memcpy(offsets, o, sizeof(o));
    }
    int nearest = 0;
    float minDist = 0.0f;
    for (int i = 0; i < 4; ++i)
    {
        const float dx = centres[i][0] - relX;
        const float dy = centres[i][1] - relY;
        const float dist = dx * dx + dy * dy;
        if (i == 0 || dist < minDist)
        {
            minDist = dist;
            nearest = i;
        }
    }
    outColumn = refX + offsets[nearest][0];
    outRow = refY + offsets[nearest][1];
}

bool Tilemap::MapPixelSize(int32_t& outWidth, int32_t& outHeight) const
{
    if (IsInfinite())
    {
        return false;
    }
    const int32_t w = static_cast<int32_t>(m_MHeader.mapWidth);
    const int32_t h = static_cast<int32_t>(m_MHeader.mapHeight);
    const int32_t tw = m_MHeader.tileWidth;
    const int32_t th = m_MHeader.tileHeight;
    if (IsStaggered())
    {
        // Tiled's HexagonalRenderer::mapSize.
        const StaggerGrid& g = m_Stagger;
        if (g.staggerX)
        {
            outWidth = w * g.columnWidth + g.sideOffsetX;
            outHeight = h * (g.tileHeight + g.sideLengthY) + (w > 1 ? g.rowHeight : 0);
        }
        else
        {
            outWidth = w * (g.tileWidth + g.sideLengthX) + (h > 1 ? g.columnWidth : 0);
            outHeight = h * g.rowHeight + g.sideOffsetY;
        }
        return true;
    }
    if (IsIsometric())
    {
        outWidth = (w + h) * tw / 2;
        outHeight = (w + h) * th / 2;
        return true;
    }
    outWidth = w * tw;
    outHeight = h * th;
    return true;
}

std::string Tilemap::GetString(uint32_t offset) const
{
    // Offsets are from the start of the string pool, as the baker counts them.
    if (offset >= m_StringPool.size())
    {
        return {};
    }
    const char* p = m_StringPool.data() + offset;
    size_t maxLen = m_StringPool.size() - offset;
    size_t n = strnlen(p, maxLen);
    return std::string(p, n);
}

bool Tilemap::ComputeOrigin(float& outX, float& outY) const
{
    // DTilemapObject::name is an inline char[32], not a string-pool offset, so
    // compare it directly. strncmp is safe even when the name fills all 32
    // bytes with no terminator.
    for (const auto& obj : m_MObjects)
    {
        if (std::strncmp(obj.name, "origin", sizeof(obj.name)) == 0)
        {
            ObjectToPixels(static_cast<float>(obj.x), static_cast<float>(obj.y), outX, outY);
            return true;
        }
    }
    return false;
}

bool Tilemap::ComputeAuthoredBounds(int32_t& outMinTileX, int32_t& outMinTileY, int32_t& outWidthTiles,
                                    int32_t& outHeightTiles) const
{
    if (!IsInfinite())
    {
        outMinTileX = 0;
        outMinTileY = 0;
        outWidthTiles = static_cast<int32_t>(m_MHeader.mapWidth);
        outHeightTiles = static_cast<int32_t>(m_MHeader.mapHeight);
        return outWidthTiles > 0 && outHeightTiles > 0;
    }
    if (m_MIndex.empty())
    {
        return false;
    }

    int32_t minCx = m_MIndex[0].chunkX, maxCx = m_MIndex[0].chunkX;
    int32_t minCy = m_MIndex[0].chunkY, maxCy = m_MIndex[0].chunkY;
    for (const auto& e : m_MIndex)
    {
        if (e.chunkX < minCx)
        {
            minCx = e.chunkX;
        }
        if (e.chunkX > maxCx)
        {
            maxCx = e.chunkX;
        }
        if (e.chunkY < minCy)
        {
            minCy = e.chunkY;
        }
        if (e.chunkY > maxCy)
        {
            maxCy = e.chunkY;
        }
    }
    outMinTileX = minCx * static_cast<int32_t>(m_MHeader.chunkWidth);
    outMinTileY = minCy * static_cast<int32_t>(m_MHeader.chunkHeight);
    outWidthTiles = (maxCx - minCx + 1) * static_cast<int32_t>(m_MHeader.chunkWidth);
    outHeightTiles = (maxCy - minCy + 1) * static_cast<int32_t>(m_MHeader.chunkHeight);
    return true;
}

void RegisterTilemapLoader()
{
    Deki::AssetManager::RegisterLoader(
        Tilemap::kAssetTypeName, [](const char* path) -> void* { return Tilemap::Load(path); },
        [](void* asset) { delete static_cast<Tilemap*>(asset); });
}

}  // namespace DekiTiledMap
