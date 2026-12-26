// texture reload.
//
// Why not a mesh reload: MRF_ReloadMesh does NOT re-read textures. The engine caches a
// texture once per path in BSResource::EntryDB<BSTextureDB> and every shape using that path shares ONE NiSourceTexture.
// So instead of evicting the cache entry and re-binding every shape, this swaps the GPU objects INSIDE the shared
// NiSourceTexture: every user of the path sees the new pixels on the next frame, and nothing else changes.
//
// Built on CommonLib's BSShaderManager::GetTexture, NiSourceTexture::rendererTexture, NiTexture::RendererData and BSGraphics::Renderer::GetDevice.
// Ownership: RendererData holds one reference on each of texture and view, released when the engine destroys the
// texture. The new pair is handed over with exactly one reference each; the old pair keeps the engine's references
// in a retire list and is released ~10 s later, so a frame or worker that read the old pointer never sees it freed.
//
// `from`: the new pixels can come from any DDS on disk, so the winning file is never touched and
// an archive-only texture can be previewed. The engine's own pair is then kept (not retired) with a reference on its
// NiSourceTexture, and revert puts exactly that pair back.
//
// Limits of the plain reload (no `from`), stated in every reply: it reads the loose file through the game's own file system view (MO2's VFS), so an
// archive-only texture cannot be reloaded, and a file CREATED after launch (a new path in a mod folder) is NOT in that
// view: ,, "no loose file". Only overwriting a file that existed at launch works. A path the game has not loaded yet is loaded by GetTexture first, which makes the reload a no-op.
#include "TextureReload.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <d3d11.h>
#include <DDSTextureLoader.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <format>
#include <map>

namespace TextureReload
{
    using json = nlohmann::json;

    namespace
    {
        struct Retired
        {
            ID3D11Texture2D*                      texture;
            ID3D11ShaderResourceView*             view;
            std::chrono::steady_clock::time_point at;
        };
        std::vector<Retired> g_retired;   // game thread only

        // A path showing a `from` file. source carries a manual reference (no smart pointer: a static one would release
        // into the engine while the process exits), so the game cannot drop the texture while it is previewed.
        struct Preview
        {
            RE::NiSourceTexture*      source;
            ID3D11Texture2D*          texture;   // the engine's own pair, with the engine's references
            ID3D11ShaderResourceView* view;
            std::uint16_t             width, height;
            ID3D11Texture2D*          ours;      // what the preview put in; anything else there = someone replaced it since
            std::string               from;
        };
        std::map<std::string, Preview> g_previews;   // game thread only

        RE::NiTexture::RendererData* Data(RE::NiSourceTexture* s) { return s ? reinterpret_cast<RE::NiTexture::RendererData*>(s->rendererTexture) : nullptr; }
        void Retire(ID3D11Texture2D* t, ID3D11ShaderResourceView* v) { g_retired.push_back({t, v, std::chrono::steady_clock::now()}); }

        // true = the engine's pair is back in place; false = the slot held something else, so only our hold was dropped
        bool EndPreview(const Preview& p, bool restore)
        {
            auto* rd = Data(p.source);
            const bool put = restore && rd && rd->texture == p.ours;
            if (put) {
                Retire(rd->texture, rd->resourceView);
                rd->texture = p.texture;
                rd->resourceView = p.view;
                rd->width = p.width;
                rd->height = p.height;
            } else {
                Retire(p.texture, p.view);
            }
            p.source->DecRefCount();
            return put;
        }

        void ReleaseRetired();
    }

    // the logic DLL releases every retired pair before it unloads (game thread).
    int ReleaseAll()
    {
        for (auto& [_, p] : g_previews) EndPreview(p, true);   // the next copy knows nothing of them: put the originals back
        g_previews.clear();
        const int n = static_cast<int>(g_retired.size());
        for (auto& r : g_retired) {
            if (r.view) r.view->Release();
            if (r.texture) r.texture->Release();
        }
        g_retired.clear();
        return n;
    }
    int RetiredCount() { return static_cast<int>(g_retired.size()); }

    namespace
    {
        void ReleaseRetired()
        {
            const auto now = std::chrono::steady_clock::now();
            std::erase_if(g_retired, [&](const Retired& r) {
                if (now - r.at < std::chrono::seconds(10)) return false;
                if (r.view) r.view->Release();
                if (r.texture) r.texture->Release();
                return true;
            });
        }

        // "Textures/Armor/X.dds", "data\textures\armor\x.dds" and "armor\x.dds" all become "textures\armor\x.dds"
        std::string Normalize(std::string p)
        {
            std::replace(p.begin(), p.end(), '/', '\\');
            std::transform(p.begin(), p.end(), p.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            while (!p.empty() && p.front() == '\\') p.erase(p.begin());
            if (p.rfind("data\\", 0) == 0) p.erase(0, 5);
            if (p.rfind("textures\\", 0) != 0) p = "textures\\" + p;
            return p;
        }

        json Desc(ID3D11Texture2D* t)
        {
            if (!t) return nullptr;
            D3D11_TEXTURE2D_DESC d{};
            t->GetDesc(&d);
            return {{"width", d.Width}, {"height", d.Height}, {"mips", d.MipLevels}, {"arraySize", d.ArraySize},
                    {"dxgiFormat", static_cast<int>(d.Format)}};
        }

        json ReloadOne(ID3D11Device* dev, const std::string& asked, const std::string& from)
        {
            const std::string key = Normalize(asked);
            json r = {{"path", key}};
            const bool preview = !from.empty();
            const auto file = preview ? std::filesystem::path(std::u8string(from.begin(), from.end())) : std::filesystem::path("Data") / key;
            if (preview && !file.is_absolute()) {
                r["error"] = "from must be a full path to a .dds file";
                return r;
            }
            std::error_code ec;
            if (!std::filesystem::is_regular_file(file, ec)) {
                if (preview) {
                    r["error"] = "no such file: " + from;
                    return r;
                }
                r["error"] = "no loose file Data\\" + key + " in the game's view (an archive-only texture cannot be reloaded, and MO2 does not show a file created after launch: overwrite one that existed at launch, or relaunch)";
                return r;
            }
            RE::NiPointer<RE::NiTexture> tex;
            RE::BSShaderManager::GetTexture(key.c_str(), true, tex, false);
            auto* src = tex ? skyrim_cast<RE::NiSourceTexture*>(tex.get()) : nullptr;
            auto* rd = src ? reinterpret_cast<RE::NiTexture::RendererData*>(src->rendererTexture) : nullptr;
            if (!rd || !rd->texture || !rd->resourceView) {
                r["error"] = "the game holds no renderer texture for this path";
                return r;
            }
            // a path the game cannot find may answer with a shared stand-in: swapping that would repaint unrelated objects
            const std::string held = src->name.c_str() ? Normalize(src->name.c_str()) : std::string{};
            if (held != key) {
                r["error"] = "the game answered with another texture (" + held + "), so this path does not exist for it";
                return r;
            }
            ID3D11Resource*           res = nullptr;
            ID3D11ShaderResourceView* view = nullptr;
            const HRESULT hr = DirectX::CreateDDSTextureFromFile(dev, file.wstring().c_str(), &res, &view);
            if (FAILED(hr) || !res || !view) {
                if (res) res->Release();
                if (view) view->Release();
                r["error"] = std::format("DDS load failed, HRESULT {:08X}", static_cast<std::uint32_t>(hr));
                return r;
            }
            ID3D11Texture2D* t2 = nullptr;
            res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&t2));
            res->Release();
            if (!t2) {
                view->Release();
                r["error"] = "the file is not a 2D texture";
                return r;
            }
            r["before"] = Desc(rd->texture);
            r["after"] = Desc(t2);
            D3D11_TEXTURE2D_DESC d{}, was{};
            t2->GetDesc(&d);
            rd->texture->GetDesc(&was);
            if (d.ArraySize != was.ArraySize || (d.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) != (was.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE)) {
                t2->Release();
                view->Release();
                r["error"] = "a cube map or texture array can only be replaced by one of the same shape";
                return r;
            }
            const auto it = g_previews.find(key);
            const bool ours = it != g_previews.end() && it->second.source == src && it->second.ours == rd->texture;
            if (it != g_previews.end() && !ours) {   // replaced behind our back: what is there now counts as the original
                EndPreview(it->second, false);
                g_previews.erase(it);
            }
            if (preview && !ours) {
                src->IncRefCount();
                g_previews[key] = {src, rd->texture, rd->resourceView, rd->width, rd->height, t2, from};   // kept, not retired
            } else {
                Retire(rd->texture, rd->resourceView);
                if (ours && preview) {
                    it->second.ours = t2;   // a second try: the kept original stays the original
                    it->second.from = from;
                } else if (ours) {          // plain reload over a preview: the game's file is the truth again
                    EndPreview(it->second, false);
                    g_previews.erase(it);
                }
            }
            rd->texture = t2;            // takes over our one reference
            rd->resourceView = view;     // likewise
            rd->width = static_cast<std::uint16_t>(std::min<UINT>(d.Width, 0xFFFF));
            rd->height = static_cast<std::uint16_t>(std::min<UINT>(d.Height, 0xFFFF));
            r["swapped"] = true;
            return r;
        }
    }

    json Revert(const std::vector<std::string>& paths)
    {
        ReleaseRetired();
        json out = json::array();
        std::vector<std::string> keys;
        for (const auto& p : paths) keys.push_back(Normalize(p));
        if (keys.empty()) for (const auto& [k, _] : g_previews) keys.push_back(k);
        for (const auto& k : keys) {
            const auto it = g_previews.find(k);
            if (it == g_previews.end()) {
                out.push_back({{"path", k}, {"error", "no preview on this path"}});
                continue;
            }
            const bool put = EndPreview(it->second, true);
            g_previews.erase(it);
            out.push_back(put ? json{{"path", k}, {"reverted", true}}
                              : json{{"path", k}, {"reverted", false}, {"why", "something else replaced it since; left alone"}});
        }
        return {{"results", out}, {"previews", g_previews.size()}};
    }

    // The view, not RendererData's own width and height: the game leaves those at 0 for what it loads itself.
    std::pair<unsigned, unsigned> PictureSize(RE::NiSourceTexture* s)
    {
        const auto* rd = Data(s);
        auto* view = rd ? reinterpret_cast<::ID3D11ShaderResourceView*>(rd->resourceView) : nullptr;
        if (!view) return {0, 0};
        ::ID3D11Resource* resource = nullptr;
        view->GetResource(&resource);
        if (!resource) return {0, 0};
        std::pair<unsigned, unsigned> out{0, 0};
        ::ID3D11Texture2D* texture = nullptr;
        if (SUCCEEDED(resource->QueryInterface(__uuidof(::ID3D11Texture2D), reinterpret_cast<void**>(&texture))) && texture) {
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            out = {desc.Width, desc.Height};
            texture->Release();
        }
        resource->Release();
        return out;
    }

    json Reload(const std::vector<std::pair<std::string, std::string>>& paths)
    {
        ReleaseRetired();
        auto* dev = reinterpret_cast<ID3D11Device*>(RE::BSGraphics::Renderer::GetDevice());
        if (!dev) return {{"error", "the renderer's D3D11 device is not available"}};
        if (paths.empty()) return {{"error", "Missing 'path' or 'paths'"}};
        json out = json::array();
        int swapped = 0;
        for (const auto& [p, from] : paths) {
            if (p.empty()) continue;
            auto r = ReloadOne(dev, p, from);
            swapped += r.value("swapped", false) ? 1 : 0;
            out.push_back(std::move(r));
            if (out.size() >= 50) break;
        }
        json live = json::object();
        for (const auto& [k, p] : g_previews) live[k] = p.from;
        return {{"results", out}, {"swapped", swapped}, {"previews", live}, {"retiredPending", g_retired.size()},
                {"note", "Every shape using a swapped path shows the new texture from the next frame. Without `from` "
                         "only a loose file the game can see is read."}};
    }
}
