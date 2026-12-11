#include "Tileset.h"

#include <cstring>
#include <memory>

#include <deki/LogSystem.h>
#include <deki/assets/AssetManager.h>
#include <deki/providers/FileSystem.h>

namespace DekiTiledMap
{

Tileset::~Tileset() = default;

Tileset* Tileset::Load(const char* dtilesetPath)
{
    if (!dtilesetPath)
    {
        return nullptr;
    }

    // Through the engine filesystem, never stdio: on a device and in the
    // simulator the path starts with the "S:/" mount, which only IFileSystem
    // resolves.
    Deki::IFileSystem* fs = Deki::FileSystem::GetFileSystemForPath(dtilesetPath);
    if (!fs)
    {
        DEKI_LOG_ERROR("Tileset::Load: no filesystem provider available");
        return nullptr;
    }

    Deki::IFileSystem::FileHandle f = fs->OpenFile(dtilesetPath, Deki::IFileSystem::OpenMode::ReadBinary);
    if (!f)
    {
        DEKI_LOG_ERROR("Tileset::Load: cannot open '%s'", dtilesetPath);
        return nullptr;
    }

    DTilesetHeader hdr{};
    if (fs->ReadFile(f, &hdr, kDTilesetHeaderV1Size) != kDTilesetHeaderV1Size)
    {
        fs->CloseFile(f);
        DEKI_LOG_ERROR("Tileset::Load: short read on header for '%s'", dtilesetPath);
        return nullptr;
    }
    if (std::memcmp(hdr.magic, "DTS1", 4) != 0 || (hdr.version != 1 && hdr.version != 2))
    {
        fs->CloseFile(f);
        DEKI_LOG_ERROR("Tileset::Load: bad magic/version in '%s'", dtilesetPath);
        return nullptr;
    }

    const size_t extra = sizeof(hdr) - kDTilesetHeaderV1Size;
    if (hdr.version >= 2 && fs->ReadFile(f, &hdr.margin, extra) != extra)
    {
        fs->CloseFile(f);
        DEKI_LOG_ERROR("Tileset::Load: short read on header for '%s'", dtilesetPath);
        return nullptr;
    }

    // Counts and offsets come from the file, so each table is checked against
    // its size, in 64 bits, as Tilemap::Load does. Otherwise a huge count could
    // make resize() abort on the device, and the frame total could wrap.
    const long fileSizeL = fs->GetFileSize(f);
    const uint64_t fileBytes = fileSizeL > 0 ? static_cast<uint64_t>(fileSizeL) : 0;
    auto inFile = [fileBytes](uint64_t offset, uint64_t count, uint64_t elem)
    { return offset <= fileBytes && count <= (fileBytes - offset) / elem; };
    auto readAt = [&](uint64_t offset, void* into, uint64_t bytes)
    {
        fs->SeekFile(f, static_cast<long>(offset), Deki::IFileSystem::SeekOrigin::Begin);
        return fs->ReadFile(f, into, static_cast<size_t>(bytes)) == static_cast<size_t>(bytes);
    };
    auto damaged = [&](const char* what) -> Tileset*
    {
        fs->CloseFile(f);
        DEKI_LOG_ERROR("Tileset::Load: '%s' is damaged (%s)", dtilesetPath, what);
        return nullptr;
    };
    if (!inFile(hdr.animTableOffset, hdr.animCount, sizeof(DTileAnimation)) ||
        !inFile(hdr.collisionTableOffset, hdr.collisionCount, sizeof(DTileCollision)))
    {
        return damaged("a table runs past the end of the file");
    }

    // The constructor is private, so make_unique cannot reach it.
    std::unique_ptr<Tileset> ts(new Tileset());
    ts->m_MHeader = hdr;
    ts->m_MAtlas.guid = std::string(hdr.atlasGuid, strnlen(hdr.atlasGuid, 36));
    auto fail = [&](const char* what) -> Tileset* { return damaged(what); };

    if (hdr.animCount > 0)
    {
        ts->m_MAnims.resize(hdr.animCount);
        if (!readAt(hdr.animTableOffset, ts->m_MAnims.data(), uint64_t(sizeof(DTileAnimation)) * hdr.animCount))
        {
            return fail("short animation table");
        }

        // The frames, which the baker writes in one block right after the
        // animation table.
        uint64_t totalFrames = 0;
        for (const auto& a : ts->m_MAnims)
        {
            totalFrames += a.frameCount;
        }
        const uint32_t firstOffset = ts->m_MAnims.front().frameOffset;
        if (!inFile(firstOffset, totalFrames, sizeof(DTileAnimationFrame)))
        {
            return fail("animation frames run past the end of the file");
        }
        if (totalFrames > 0)
        {
            ts->m_AnimFrames.resize(static_cast<size_t>(totalFrames));
            if (!readAt(firstOffset, ts->m_AnimFrames.data(), sizeof(DTileAnimationFrame) * totalFrames))
            {
                return fail("short animation frames");
            }
        }
    }

    if (hdr.collisionCount > 0)
    {
        ts->m_MCollisions.resize(hdr.collisionCount);
        if (!readAt(hdr.collisionTableOffset, ts->m_MCollisions.data(),
                    uint64_t(sizeof(DTileCollision)) * hdr.collisionCount))
        {
            return fail("short collision table");
        }
    }

    fs->CloseFile(f);
    return ts.release();
}

Deki2D::Sprite* Tileset::Atlas() const
{
    return m_MAtlas.Get();
}

void Tileset::GetTileRect(uint32_t localId, int& x, int& y, int& w, int& h) const
{
    const uint32_t cols = m_MHeader.columns ? m_MHeader.columns : 1;
    x = static_cast<int>(m_MHeader.margin + (localId % cols) * (m_MHeader.tileWidth + m_MHeader.spacing));
    y = static_cast<int>(m_MHeader.margin + (localId / cols) * (m_MHeader.tileHeight + m_MHeader.spacing));
    w = m_MHeader.tileWidth;
    h = m_MHeader.tileHeight;
}

const DTileAnimation* Tileset::GetAnimation(uint32_t localId) const
{
    for (const auto& a : m_MAnims)
    {
        if (a.localId == localId)
        {
            return &a;
        }
    }
    return nullptr;
}

const DTileCollision* Tileset::GetCollision(uint32_t localId) const
{
    for (const auto& c : m_MCollisions)
    {
        if (c.localId == localId)
        {
            return &c;
        }
    }
    return nullptr;
}

const DTileAnimationFrame* Tileset::GetAnimationFrames(const DTileAnimation& a) const
{
    if (m_AnimFrames.empty() || m_MAnims.empty())
    {
        return nullptr;
    }
    const uint32_t base = m_MAnims.front().frameOffset;
    if (a.frameOffset < base)
    {
        return nullptr;
    }
    const uint32_t idx = (a.frameOffset - base) / sizeof(DTileAnimationFrame);
    if (uint64_t(idx) + a.frameCount > m_AnimFrames.size())
    {
        return nullptr;
    }
    return &m_AnimFrames[idx];
}

void RegisterTilesetLoader()
{
    Deki::AssetManager::RegisterLoader(
        Tileset::kAssetTypeName, [](const char* path) -> void* { return Tileset::Load(path); },
        [](void* asset) { delete static_cast<Tileset*>(asset); });
}

}  // namespace DekiTiledMap
