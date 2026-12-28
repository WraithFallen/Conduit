#include "MeshInspect.h"
#include "Helpers.h"
#include "TextureReload.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <string_view>
#include <vector>

// Read-only, game thread. Everything comes from the scene graph as it stands, after texture sets, swaps and scripts, which the
// mesh file on disk cannot tell.
namespace Conduit::MeshInspect {
    namespace {
        using Tex = RE::BSTextureSet::Texture;
        constexpr const char* kSlots[] = { "diffuse", "normal", "glow/skin", "height/detail", "environment", "environment mask", "inner layer/tint", "backlight/specular" };
        constexpr const char* kShaders[] = { "default", "environment map", "glow map", "parallax", "face", "face tint", "hair tint", "parallax occlusion", "landscape",
            "LOD landscape", "10", "multilayer parallax", "tree animation", "13", "snow", "LOD objects HD", "eye", "cloud", "LOD landscape noise", "landscape LOD blend" };
        constexpr const char* kLayers[] = { "unidentified", "static", "anim static", "transparent", "clutter", "weapon", "projectile", "spell", "biped", "trees", "props",
            "water", "trigger", "terrain", "trap", "non collidable", "cloud trap", "ground", "portal", "debris small", "debris large", "acoustic space", "actor zone",
            "projectile zone", "gas trap", "shell casing", "transparent wall", "invisible wall", "transparent small anim", "clutter large", "char controller", "stair helper",
            "dead biped", "biped no cc", "avoid box", "collision box", "camera sphere", "door detection", "cone projectile", "camera", "item picker", "line of sight",
            "pathing pick", "unused", "unused", "spell explosion", "dropping pick" };
        constexpr const char* kMotions[] = { "invalid", "dynamic", "sphere", "box", "keyframed", "fixed", "thin box", "character" };

        template <std::size_t N> std::string Name(const char* const (&names)[N], int i) { return i >= 0 && i < static_cast<int>(N) ? names[i] : std::to_string(i); }
        double R(float v) { return std::round(static_cast<double>(v) * 10) / 10; }
        std::string Lower(std::string s) { for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return s; }
        json Pos(const RE::NiPoint3& p) { return { R(p.x), R(p.y), R(p.z) }; }

        std::string Path(const char* raw) {   // as a mod folder spells it, without "data\" and "textures\"
            std::string s = raw ? Lower(raw) : std::string();
            std::replace(s.begin(), s.end(), '/', '\\');
            // the game keeps what follows the last "textures\\", so an author's own "c:\\...\\textures\\x.dds" still loads x.dds
            if (const auto at = s.rfind("textures\\"); at != std::string::npos && (at == 0 || s[at - 1] == '\\')) s.erase(0, at + 9);
            else if (s.starts_with("data\\")) s.erase(0, 5);
            return s;
        }

        const char* ShapeType(int t) {
            static const std::map<int, const char*> n = { {1, "sphere"}, {2, "cylinder"}, {3, "triangle"}, {4, "box"}, {5, "capsule"}, {6, "convex"}, {7, "collection"},
                {8, "tree"}, {9, "list"}, {10, "mopp (mesh)"}, {11, "convex, moved"}, {12, "convex, turned"}, {13, "height field"}, {14, "extended mesh"}, {15, "transform"},
                {16, "compressed mesh"}, {17, "compound"} };
            const auto it = n.find(t);
            return it == n.end() ? "other" : it->second;
        }

        struct Walk {
            std::string find;
            std::size_t limit = 40;
            std::map<const RE::NiAVObject*, const RE::TESForm*> parts;   // worn part -> its item
            json shapes = json::array(), collision = json::array(), problems = json::array();
            std::size_t total = 0, hidden = 0, matched = 0, triangles = 0, bodies = 0, old = 0;
            std::set<const RE::NiAVObject*> seen;

            void Texture(json& list, json& shape, const char* slot, const char* wanted, RE::NiSourceTexture* shown, bool loadsHere) {
                const std::string want = Path(wanted);
                const std::string have = shown ? Path(shown->name.c_str()) : std::string();
                if (want.empty() && have.empty()) return;
                json t = {{"slot", slot}, {"path", want.empty() ? have : want}};
                if (loadsHere) {
                    const auto size = shown ? TextureReload::PictureSize(shown) : std::pair{0u, 0u};
                    if (size.first) t["size"] = std::format("{}x{}", size.first, size.second);
                    // a texture out of a game archive has no name here (all of them): only a loose file's can be compared
                    if (!shown) t["state"] = "not loaded";
                    else if (!size.first) t["state"] = "no picture behind it";
                    else if (!want.empty() && !have.empty() && have != want) t["shows"] = have;
                    if (!shape.contains("hidden") && shape.value("triangles", 1) > 0 && (t.contains("state") || t.contains("shows"))) problems.push_back({{"shape", shape["name"]}, {"texture", t}});
                }
                list.push_back(std::move(t));
            }

            void Shape(RE::BSGeometry* g, bool isHidden, const RE::TESForm* item) {
                ++total;
                if (isHidden) ++hidden;
                json s = {{"name", g->name.empty() ? "(no name)" : Helpers::Utf8(g->name.c_str())}};
                auto& rt = g->GetGeometryRuntimeData();
                // Worn and skinned shapes count nothing themselves: their triangles are in the skin's parts
                const auto* cut = rt.skinInstance ? rt.skinInstance->skinPartition.get() : nullptr;
                const std::uint32_t cuts = cut && cut->partitions.data() && cut->numPartitions <= 64 ? cut->numPartitions : 0;
                if (auto* tri = g->AsTriShape()) {
                    std::size_t faces = tri->GetTrishapeRuntimeData().triangleCount, corners = tri->GetTrishapeRuntimeData().vertexCount;
                    if (!faces) for (std::uint32_t i = 0; i < cuts; ++i) faces += cut->partitions[i].triangles;
                    if (!corners && cuts) corners = cut->vertexCount;
                    s["triangles"] = faces;
                    s["vertices"] = corners;
                } else {
                    s["kind"] = g->GetRTTI() ? g->GetRTTI()->name : "?";   // particles, lines
                }
                if (item) s["item"] = std::format("{} {:08X}", Helpers::GetFormName(item->GetFormID()), item->GetFormID());
                if (isHidden) s["hidden"] = true;
                s["center"] = Pos(g->worldBound.center);
                s["radius"] = R(g->worldBound.radius);

                json textures = json::array();
                auto* effect = rt.properties[RE::BSGeometry::States::kEffect].get();
                auto* shader = effect ? netimmerse_cast<RE::BSShaderProperty*>(effect) : nullptr;
                if (shader && shader->material) {
                    const auto type = shader->material->GetType();
                    if (type == RE::BSShaderMaterial::Type::kLighting) {
                        auto* m = static_cast<RE::BSLightingShaderMaterialBase*>(shader->material);
                        s["shader"] = Name(kShaders, static_cast<int>(m->GetFeature()));
                        auto* set = m->textureSet.get();
                        for (int i = 0; i < 8; ++i) {
                            RE::NiSourceTexture* shown = i == 0 ? m->diffuseTexture.get() : i == 1 ? m->normalTexture.get() : nullptr;
                            Texture(textures, s, kSlots[i], set ? set->GetTexturePath(static_cast<Tex>(i)) : nullptr, shown, i < 2);
                        }
                        if (m->materialAlpha < 0.999f) s["alpha"] = R(m->materialAlpha * 100) / 100;
                    } else if (type == RE::BSShaderMaterial::Type::kEffect) {
                        auto* m = static_cast<RE::BSEffectShaderMaterial*>(shader->material);
                        s["shader"] = "effect";
                        Texture(textures, s, "source", m->sourceTexturePath.c_str(), m->sourceTexture.get(), true);
                        Texture(textures, s, "palette", m->greyscaleTexturePath.c_str(), m->greyscaleTexture.get(), false);
                    } else {
                        s["shader"] = shader->GetRTTI() ? shader->GetRTTI()->name : "?";
                    }
                    using F = RE::BSShaderProperty::EShaderPropertyFlag;
                    json flags = json::array();
                    for (const auto& [f, n] : std::initializer_list<std::pair<F, const char*>>{ {F::kTwoSided, "two sided"}, {F::kDecal, "decal"}, {F::kDynamicDecal, "dynamic decal"},
                             {F::kVertexAlpha, "vertex alpha"}, {F::kVertexColors, "vertex colours"}, {F::kSpecular, "specular"}, {F::kOwnEmit, "glows"}, {F::kModelSpaceNormals, "model space normals"},
                             {F::kEnvMap, "environment map"}, {F::kParallax, "parallax"}, {F::kRefraction, "refraction"}, {F::kProjectedUV, "snow / projected"}, {F::kMenuScreen, "PBR bit"} })
                        if (shader->flags.any(f)) flags.push_back(n);
                    if (!flags.empty()) s["flags"] = std::move(flags);
                    if (shader->alpha < 0.999f) s["fade"] = R(shader->alpha * 100) / 100;
                } else {
                    s["shader"] = nullptr;
                    if (!isHidden) problems.push_back({{"shape", s["name"]}, {"why", "no shader: it is not drawn"}});
                }
                if (!textures.empty()) s["textures"] = std::move(textures);
                if (auto* p = rt.properties[RE::BSGeometry::States::kProperty].get())
                    if (auto* a = netimmerse_cast<RE::NiAlphaProperty*>(p)) {
                        json al = json::object();
                        if (a->GetAlphaBlending()) al["blend"] = true;
                        if (a->GetAlphaTesting()) al["cutBelow"] = a->alphaThreshold;
                        if (!al.empty()) s["transparency"] = std::move(al);
                    }
                if (auto* skin = rt.skinInstance.get()) {
                    if (auto* d = netimmerse_cast<RE::BSDismemberSkinInstance*>(skin)) {
                        const auto& data = d->GetRuntimeData();
                        json parts = json::array();
                        int off = 0;
                        std::size_t offTriangles = 0;
                        const int n = std::clamp(data.numPartitions, 0, 64);
                        for (int i = 0; data.partitions && i < n; ++i) {
                            const auto& p = data.partitions[i];
                            if (!p.editorVisible) {
                                ++off;
                                if (cuts == static_cast<std::uint32_t>(data.numPartitions)) offTriangles   // the two lists go side by side
                                    += cut->partitions[i].triangles;
                            }
                            parts.push_back(p.editorVisible ? json(p.slot) : json(std::format("{} off", p.slot)));
                        }
                        s["bodySlots"] = std::move(parts);
                        if (off && s.contains("triangles")) {
                            const auto all = s["triangles"].get<std::size_t>();
                            s["trianglesOff"] = off == n ? all : std::min(all, offTriangles);
                            if (off < n && !offTriangles) s["trianglesOff"] = "unknown";
                        }
                        if (n > 0 && off == n) s["allPartsOff"] = true;   // covered by other gear: normal under armour
                    } else {
                        s["skinned"] = true;
                    }
                }
                if (!isHidden && s.contains("triangles"))
                    triangles += s["triangles"].get<std::size_t>() - (s.contains("trianglesOff") && s["trianglesOff"].is_number() ? s["trianglesOff"].get<std::size_t>() : 0);
                if (!find.empty() && Lower(s.dump(-1, ' ', false, json::error_handler_t::replace)).find(find) == std::string::npos) return;
                ++matched;
                if (shapes.size() < limit) shapes.push_back(std::move(s));
            }

            // A shape of the older kind (NiTriShape and its family): the usual cast does not know it, and it has its own layout.
            static bool OldShape(const RE::NiAVObject* o) {
                for (const auto* r = o->GetRTTI(); r; r = r->GetBaseRTTI())
                    if (r->GetName() && std::string_view(r->GetName()) == "NiGeometry") return true;
                return false;
            }
            void Old(RE::NiAVObject* o, bool isHidden, const RE::TESForm* item) {
                ++total;
                ++old;
                if (isHidden) ++hidden;
                json s = {{"name", o->name.empty() ? "(no name)" : Helpers::Utf8(o->name.c_str())}, {"kind", o->GetRTTI()->GetName()},
                          {"note", "older kind of shape: only its place and corners are read, and trianglesShown leaves it out"}};
                // its data and its skin lie side by side, and headers disagree on which comes first: the object says itself what it is
                const auto& two = static_cast<const RE::NiGeometry*>(o)->GetRuntimeData();
                for (const auto* p : { reinterpret_cast<const RE::NiObject*>(two.m_spSkinInstance.get()), reinterpret_cast<const RE::NiObject*>(two.m_spModelData.get()) })
                    for (const auto* r = p ? p->GetRTTI() : nullptr; r; r = r->GetBaseRTTI())
                        if (r->GetName() && std::string_view(r->GetName()) == "NiGeometryData") { s["vertices"] = reinterpret_cast<const RE::NiGeometryData*>(p)->vertices; break; }
                if (item) s["item"] = std::format("{} {:08X}", Helpers::GetFormName(item->GetFormID()), item->GetFormID());
                if (isHidden) s["hidden"] = true;
                s["center"] = Pos(o->worldBound.center);
                s["radius"] = R(o->worldBound.radius);
                if (!find.empty() && Lower(s.dump(-1, ' ', false, json::error_handler_t::replace)).find(find) == std::string::npos) return;
                ++matched;
                if (shapes.size() < limit) shapes.push_back(std::move(s));
            }

            // Which child a switch shows (NiSwitchNode's index, as newer CommonLibSSE-NG headers have it); -1 = none
            static std::int32_t Shown(const RE::NiAVObject* sw) { return *reinterpret_cast<const std::int32_t*>(reinterpret_cast<const std::uint8_t*>(sw) + 0x12C); }

            void Body(RE::NiAVObject* o) {
                auto* c = o->collisionObject.get();
                auto* bhk = c ? c->AsBhkNiCollisionObject() : nullptr;
                auto* world = bhk && bhk->body ? static_cast<RE::hkpWorldObject*>(bhk->body->referencedObject.get()) : nullptr;
                if (!world) return;
                ++bodies;
                if (collision.size() >= limit) return;
                const int layer = static_cast<int>(world->collidable.broadPhaseHandle.collisionFilterInfo & 0x7F);
                json b = {{"node", o->name.empty() ? "(no name)" : Helpers::Utf8(o->name.c_str())}, {"layer", Name(kLayers, layer)}};
                if (const auto* shape = world->collidable.shape) b["shape"] = ShapeType(static_cast<int>(shape->type));
                else b["shape"] = nullptr;
                if (world->collidable.broadPhaseHandle.type == 1) {   // entity, not a phantom
                    auto& motion = static_cast<RE::hkpEntity*>(world)->motion;
                    b["motion"] = Name(kMotions, static_cast<int>(motion.type.underlying()));
                } else {
                    b["motion"] = "trigger volume";
                }
                if (!world->world) b["inWorld"] = false;
                collision.push_back(std::move(b));
            }

            void Node(RE::NiAVObject* o, bool isHidden, const RE::TESForm* item, int depth) {
                if (!o || depth > 200 || !seen.insert(o).second) return;
                isHidden = isHidden || o->GetAppCulled();
                if (const auto it = parts.find(o); it != parts.end()) item = it->second;
                Body(o);
                if (auto* g = o->AsGeometry()) { Shape(g, isHidden, item); return; }
                if (auto* n = o->AsNode()) {
                    const bool sw = o->AsSwitchNode() != nullptr;
                    std::int32_t at = 0;
                    for (auto& child : n->GetChildren()) Node(child.get(), isHidden || (sw && at++ != Shown(o)), item, depth + 1);
                    return;
                }
                if (OldShape(o)) Old(o, isHidden, item);
            }
        };
    }

    json Inspect(const json& params) {
        const std::string refId = params.value("refId", std::string());
        RE::TESObjectREFR* ref = nullptr;
        if (refId == "player") ref = RE::PlayerCharacter::GetSingleton();
        else try { if (auto* f = RE::TESForm::LookupByID(Helpers::ParseFormId(refId))) ref = f->As<RE::TESObjectREFR>(); } catch (...) {}
        if (!ref) return {{"error", "no placed object with this refId: " + refId}};
        const bool first = params.value("firstPerson", false) && ref->IsPlayerRef();
        auto* root = ref->Get3D(first);
        if (!root) return {{"error", ref->IsDisabled() ? "the reference is disabled, so it has no model" : "its model is not loaded: go nearer"}};
        Walk w;
        w.find = Lower(params.value("find", std::string()));
        w.limit = static_cast<std::size_t>(std::clamp(params.value("limit", 40), 1, 300));
        if (const auto& biped = ref->GetBiped(first))
            for (auto& o : biped->objects)
                if (o.partClone && o.item && Helpers::FormReadable(o.item)) w.parts.emplace(o.partClone.get(), o.item);
        w.Node(root, false, nullptr, 0);
        auto* base = ref->GetBaseObject();
        json out = {{"ref", std::format("{:08X}", ref->GetFormID())}, {"name", Helpers::GetRefName(ref)}, {"root", Helpers::Utf8(root->name.c_str())},
                    {"base", base ? json{{"formId", std::format("{:08X}", base->GetFormID())}, {"editorId", Helpers::EditorId(base)}} : json(nullptr)},
                    {"shapeCount", w.total}, {"hiddenShapes", w.hidden}, {"trianglesShown", w.triangles}};
        if (w.old) out["olderShapes"] = w.old;
        if (base)
            if (auto* m = base->As<RE::TESModel>(); m && m->GetModel()) out["model"] = Helpers::Utf8(m->GetModel());
        if (!w.find.empty()) out["matched"] = w.matched;
        if ((w.find.empty() ? w.total : w.matched) > w.shapes.size()) out["shapesLeftOut"] = (w.find.empty() ? w.total : w.matched) - w.shapes.size();
        out["shapes"] = std::move(w.shapes);
        out["problems"] = std::move(w.problems);
        if (params.value("collision", true)) {
            out["collision"] = std::move(w.collision);
            out["collisionBodies"] = w.bodies;
        }
        return out;
    }
}
