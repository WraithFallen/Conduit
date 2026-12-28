#include "CameraAim.h"
#include "Helpers.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <optional>
#include <vector>

// PlayerCamera::ToggleFreeCameraMode switches the free camera on and off; FreeCameraState's `translation` and `rotation` place it.
// An aim ends before a save, so nothing of it is saved.

namespace Conduit::CameraAim {
    namespace {
        constexpr float kDeg = 57.29578f;
        constexpr float kPi = 3.14159265f;

        struct Session {
            bool active = false;       // we switched the free camera on
            bool hudHidden = false;
            bool froze = false;
            bool wasFrozen = false;    // time stood still before the first aim
            bool showPlayer = false;   // the player's body is in the picture and can be in the way
            float setFov = 0.0f;       // what we made it; another value since is somebody else's
            RE::NiPoint3 eye;          // where the camera was put
            bool wasFirst = false;     // first person draws no body, so an aim at the player goes through third person
            float fov = 0.0f;          // the FOV to put back; 0 = not changed
            RE::NiPointer<RE::NiAVObject> hidden;   // the player's 3D, culled by us
            RE::FormID target = 0;
            std::optional<RE::NiPoint3> aim;
            std::string part;
        } g;                           // game thread only

        std::string Hex(RE::FormID id) { return std::format("{:08X}", id); }
        double R(float v, double k = 100.0) { return std::round(static_cast<double>(v) * k) / k; }
        json Vec(const RE::NiPoint3& p) { return { R(p.x), R(p.y), R(p.z) }; }

        std::optional<RE::NiPoint3> Point(const json& params, const char* key) {
            auto it = params.find(key);
            if (it == params.end() || !it->is_array() || it->size() != 3) return std::nullopt;
            RE::NiPoint3 p;
            float* out[3]{ &p.x, &p.y, &p.z };
            for (int i = 0; i < 3; ++i) {
                if (!(*it)[i].is_number()) return std::nullopt;
                *out[i] = (*it)[i].get<float>();
                if (!std::isfinite(*out[i])) return std::nullopt;
            }
            return p;
        }

        std::optional<float> Num(const json& params, const char* key) {
            auto it = params.find(key);
            if (it == params.end() || !it->is_number()) return std::nullopt;
            const float v = it->get<float>();
            return std::isfinite(v) ? std::optional(v) : std::nullopt;
        }

        RE::FreeCameraState* FreeState(RE::PlayerCamera* cam) {
            return static_cast<RE::FreeCameraState*>(cam->cameraStates[RE::CameraState::kFree].get());
        }

        // what a target looks like to a camera: the point to look at, half its height and half its width, and its heading
        struct Subject { RE::NiPoint3 aim; float halfHeight, halfWidth, heading; };

        std::optional<Subject> Measure(RE::TESObjectREFR* ref, const std::string& part) {
            auto* root = ref->Get3D(false);   // the third-person body for the player: that is what the free camera sees
            if (!root) return std::nullopt;
            const float scale = root->world.scale > 0.0f ? root->world.scale : 1.0f;
            Subject s{ root->world.translate, 32.0f, 32.0f, ref->GetAngleZ() };
            if (part == "origin") return s;
            if (auto* actor = ref->As<RE::Actor>()) {
                auto* head = root->GetObjectByName("NPC Head [Head]");
                const RE::NiPoint3 feet = root->world.translate;
                if (head) {
                    const float k = head->world.scale > 0.0f ? head->world.scale : scale;
                    if (part == "head") {
                        // the bone sits at the top of the neck and its +Y points out of the face
                        s.aim = head->world.translate + RE::NiPoint3{ 0.0f, 0.0f, 5.0f * k };
                        s.halfHeight = s.halfWidth = 13.0f * k;
                        const RE::NiPoint3 f = head->world.rotate * RE::NiPoint3{ 0.0f, 1.0f, 0.0f };
                        if (std::hypot(f.x, f.y) > 0.3f) s.heading = std::atan2(f.x, f.y);
                        return s;
                    }
                    const float top = head->world.translate.z + 14.0f * k;
                    if (top - feet.z > 20.0f) {
                        s.aim = { (feet.x + head->world.translate.x) * 0.5f, (feet.y + head->world.translate.y) * 0.5f, (feet.z + top) * 0.5f };
                        s.halfHeight = (top - feet.z) * 0.5f;
                        s.halfWidth = std::max(s.halfHeight * 0.45f, std::hypot(feet.x - head->world.translate.x, feet.y - head->world.translate.y) * 0.5f + 25.0f);
                        return s;
                    }
                }
                if (part == "head") return std::nullopt;
                if (root->worldBound.radius > 1.0f) {
                    s.aim = root->worldBound.center;
                    s.halfHeight = s.halfWidth = root->worldBound.radius * 0.8f;
                } else {
                    const float h = std::max(actor->GetHeight(), 40.0f);
                    s.aim.z += h * 0.5f;
                    s.halfHeight = s.halfWidth = h * 0.5f;
                }
                return s;
            }
            if (part == "head") return std::nullopt;
            auto* bound = ref->GetBaseObject() ? ref->GetBaseObject()->As<RE::TESBoundObject>() : nullptr;
            if (bound && bound->boundData.boundMax.x > bound->boundData.boundMin.x) {
                const auto& b = bound->boundData;
                const RE::NiPoint3 mid{ (b.boundMin.x + b.boundMax.x) * 0.5f, (b.boundMin.y + b.boundMax.y) * 0.5f, (b.boundMin.z + b.boundMax.z) * 0.5f };
                const RE::NiPoint3 half{ (b.boundMax.x - b.boundMin.x) * 0.5f, (b.boundMax.y - b.boundMin.y) * 0.5f, (b.boundMax.z - b.boundMin.z) * 0.5f };
                s.aim = root->world.translate + root->world.rotate * (mid * scale);
                // the turned box's extent along the world's up axis, and across it
                const auto& m = root->world.rotate.entry;
                s.halfHeight = (std::fabs(m[2][0]) * half.x + std::fabs(m[2][1]) * half.y + std::fabs(m[2][2]) * half.z) * scale;
                const float hx = (std::fabs(m[0][0]) * half.x + std::fabs(m[0][1]) * half.y + std::fabs(m[0][2]) * half.z) * scale;
                const float hy = (std::fabs(m[1][0]) * half.x + std::fabs(m[1][1]) * half.y + std::fabs(m[1][2]) * half.z) * scale;
                s.halfWidth = std::hypot(hx, hy);
            } else if (root->worldBound.radius > 0.0f) {
                s.aim = root->worldBound.center;
                s.halfHeight = s.halfWidth = root->worldBound.radius;
            }
            s.halfHeight = std::max(s.halfHeight, 4.0f);
            s.halfWidth = std::max(s.halfWidth, 4.0f);
            return s;
        }

        // Everyone else nearby, as upright cylinders: a ray through the collision world slips past an arm or between two legs and
        // called Hadvar clear with Alvor standing in front of him (Riverwood). Rebuilt for every aim.
        struct Body { RE::FormID ref; RE::NiPoint3 feet; float radius, height; };
        std::vector<Body> g_bodies;

        void CollectBodies(const RE::TESObjectREFR* target, const RE::NiPoint3& around) {
            g_bodies.clear();
            auto* lists = RE::ProcessLists::GetSingleton();
            if (!lists) return;
            for (auto& handle : lists->highActorHandles) {
                auto actor = handle.get();
                if (!actor || actor.get() == target || actor->IsDisabled() || actor->IsDead()) continue;   // a body lies somewhere else than it stood
                if (actor->IsPlayerRef() && !g.showPlayer) continue;
                auto* root = actor->Get3D(false);
                if (!root || root->GetAppCulled() || root->world.translate.GetDistance(around) > 13000.0f) continue;
                const float height = std::max(actor->GetHeight(), 20.0f);
                g_bodies.push_back({ actor->GetFormID(), root->world.translate, std::clamp(height * 0.2f, 8.0f, 60.0f), height });
            }
        }

        const Body* BodyBetween(const RE::NiPoint3& a, const RE::NiPoint3& b) {
            const float dx = b.x - a.x, dy = b.y - a.y, len2 = dx * dx + dy * dy;
            for (const auto& body : g_bodies) {
                const float u = len2 > 1e-4f ? std::clamp(((body.feet.x - a.x) * dx + (body.feet.y - a.y) * dy) / len2, 0.0f, 1.0f) : 0.0f;
                if (std::hypot(a.x + dx * u - body.feet.x, a.y + dy * u - body.feet.y) > body.radius) continue;
                const float z = a.z + (b.z - a.z) * u;
                if (z > body.feet.z && z < body.feet.z + body.height) return &body;
            }
            return nullptr;
        }

        // The first thing between two points in the collision world, the target and the player left out. Rays run both ways,
        // because one that starts inside a wall does not report that wall. Collision only: leaves and cloth do not count.
        struct Block { bool hit = false; RE::FormID ref = 0; bool unknown = false; };
        Block Between(const RE::NiPoint3& eye, const RE::NiPoint3& aim, RE::TESObjectREFR* target) {
            if (auto* body = BodyBetween(eye, aim)) return { true, body->ref };
            auto* player = RE::PlayerCharacter::GetSingleton();
            auto* cell = player ? player->GetParentCell() : nullptr;
            auto* world = cell ? cell->GetbhkWorld() : nullptr;
            if (!world) return { false, 0, true };
            std::uint32_t filter = 0;
            player->GetCollisionFilterInfo(filter);
            filter = (filter & 0xFFFF0000u) | static_cast<std::uint32_t>(RE::COL_LAYER::kLOS);
            const float k = RE::bhkWorld::GetWorldScale();
            // a hit on the target or the hidden player is stepped over, so a wall behind it still counts; on the way in, the
            // target itself is the end
            auto cast = [&](RE::NiPoint3 a, const RE::NiPoint3& b, bool in) -> Block {
              for (int step = 0; step < 6; ++step) {
                RE::bhkPickData pick;
                pick.rayInput.from.quad = _mm_setr_ps(a.x * k, a.y * k, a.z * k, 0.0f);
                pick.rayInput.to.quad = _mm_setr_ps(b.x * k, b.y * k, b.z * k, 0.0f);
                pick.rayInput.filterInfo = filter;
                RE::BSReadLockGuard lock(world->worldLock);
                if (!world->PickObject(pick) || !pick.rayOutput.HasHit()) return {};
                auto* ref = RE::TESHavokUtilities::FindCollidableRef(*pick.rayOutput.rootCollidable);
                if (ref && ref == target && in) return {};
                if (!ref || (ref != target && (ref != player || g.showPlayer))) return { true, ref ? ref->GetFormID() : 0 };
                const float length = a.GetDistance(b), on = length * pick.rayOutput.hitFraction + 2.0f;
                if (on >= length) return {};
                a = a + (b - a) * (on / length);
              }
              return { false, 0, true };   // too much of the target in the way to say
            };
            if (auto b = cast(eye, aim, true); b.hit) return b;
            return cast(aim, eye, false);
        }

        // Five points of the target, not one: a single ray slips under a table and calls a hidden man visible (seen in the
        // Bannered Mare). The aim point counts double. Returns the score (0 = all clear) and what is in the way.
        struct View { int hidden = 0; Block block; bool unknown = false; };
        View Look(const RE::NiPoint3& eye, const Subject& s, RE::TESObjectREFR* target) {
            const RE::NiPoint3 to = s.aim - eye;
            const float flat = std::max(std::hypot(to.x, to.y), 0.001f);
            const RE::NiPoint3 side{ to.y / flat * s.halfWidth * 0.5f, -to.x / flat * s.halfWidth * 0.5f, 0.0f };
            const RE::NiPoint3 up{ 0.0f, 0.0f, s.halfHeight * 0.7f };
            View v;
            const RE::NiPoint3 points[]{ s.aim, s.aim + up, s.aim + side, s.aim - side, s.aim - up };
            for (int i = 0; i < 5; ++i) {
                const Block b = Between(eye, points[i], target);
                v.unknown |= b.unknown;
                if (!b.hit) continue;
                v.hidden += i == 0 ? 2 : 1;
                if (!v.block.hit) v.block = b;
            }
            return v;
        }

        float LandAt(const RE::NiPoint3& p) {
            auto* tes = RE::TES::GetSingleton();
            float z = -1e9f;
            if (!tes || tes->interiorCell || !tes->GetLandHeight(p, z)) return -1e9f;
            return z;
        }

        // A menu's own camera (the Tween menu) lies over the free one: closing it would bring back a free camera nobody owns.
        // CommonLib calls the list plain pointers, but each entry holds a reference, and stepping back gives it up: an entry
        // changed without that count let the game delete a camera state still in use. Entries are changed in place, never fewer.
        void DropCovered(RE::PlayerCamera* cam) {
            auto* free = cam->cameraStates[RE::CameraState::kFree].get();
            auto* third = cam->cameraStates[RE::CameraState::kThirdPerson].get();
            auto* first = cam->cameraStates[RE::CameraState::kFirstPerson].get();
            auto& back = cam->tempReturnStates;
            for (auto& s : back)
                if (s && (s == free || (g.wasFirst && s == third))) {
                    auto* now = g.wasFirst ? first : third;
                    if (!now) continue;
                    now->IncRef();
                    s->DecRef();   // the camera's own table still holds it, so this is never the last one
                    s = now;
                }
        }
        bool Covered(RE::PlayerCamera* cam) {
            auto* free = cam->cameraStates[RE::CameraState::kFree].get();
            return std::find(cam->tempReturnStates.begin(), cam->tempReturnStates.end(), free) != cam->tempReturnStates.end();
        }

        // Why the camera cannot be taken now. Going in and out of the free camera runs the current state's own end and
        // begin, which is harmless for the two walking views and furniture only.
        std::string NotNow(RE::PlayerCamera* cam, RE::PlayerCharacter* player) {
            const auto id = cam->currentState->id;
            if (id == RE::CameraState::kFree) return g.active ? "" : "The free camera is already on (tfc): switch it off first, or it would lose its place";
            if (id == RE::CameraState::kTween) return "A menu with its own camera is open: close it first";
            if (player->IsOnMount()) return "The player is riding: dismount first";
            if (player->IsInKillMove()) return "A kill move is playing";
            if (id != RE::CameraState::kFirstPerson && id != RE::CameraState::kThirdPerson && id != RE::CameraState::kFurniture)
                return std::format("The game is using a camera of its own now (state {})", static_cast<int>(id));
            return {};
        }

        void ShowPlayer() {
            if (g.hidden) g.hidden->SetAppCulled(false);
            g.hidden.reset();
        }
    }

    json Release() {
        auto* cam = RE::PlayerCamera::GetSingleton();
        json out = {{"released", g.active}};
        if (cam) {
            auto* main = RE::Main::GetSingleton();
            const bool frozen = main && (g.froze ? g.wasFrozen : main->freezeTime);
            if (g.active && cam->IsInFreeCameraMode()) cam->ToggleFreeCameraMode(false);
            else if (g.active) DropCovered(cam);
            if (g.wasFirst && cam->IsInThirdPerson()) cam->ForceFirstPerson();
            if (g.fov > 0.0f && std::fabs(cam->worldFOV - g.setFov) < 0.01f) cam->worldFOV = g.fov;
            if (main && (g.active || g.froze)) main->freezeTime = frozen;   // the toggle cleared it
        }
        if (g.hudHidden) if (auto* ui = RE::UI::GetSingleton(); ui && !ui->IsShowingMenus()) ui->ShowMenus(true);
        ShowPlayer();
        g = {};
        out["freeCamera"] = cam && cam->IsInFreeCameraMode();
        return out;
    }

    void OnLeaveGame() {
        if (g.active || g.hudHidden || g.froze || g.fov > 0.0f || g.hidden || g.wasFirst) Release();
    }

    namespace {
    json AimNow(const json& params) {
        auto* cam = RE::PlayerCamera::GetSingleton();
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* view = RE::Main::WorldRootCamera();
        auto* ui = RE::UI::GetSingleton();
        if (!cam || !cam->currentState || !player || !player->GetParentCell() || !player->Get3D(false) || !view || !ui)
            return {{"error", "No game is loaded, or the camera is not ready"}};
        if (ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) return {{"error", "A loading screen is open"}};
        auto* free = FreeState(cam);
        if (!free) return {{"error", "The free camera state is missing"}};
        if (auto why = NotNow(cam, player); !why.empty()) return {{"error", why}};
        if (g.active && !cam->IsInFreeCameraMode() && !Covered(cam)) g.active = false;   // somebody left it by hand

        // everything is checked before anything is changed
        for (const char* key : { "point", "pos" })
            if (params.contains(key) && !params[key].is_null() && !Point(params, key)) return {{"error", std::string(key) + " must be three numbers"}};
        std::string part = params.value("part", std::string("whole"));
        if (part != "whole" && part != "head" && part != "origin") return {{"error", "part must be whole, head or origin"}};
        const auto pos = Point(params, "pos");
        const auto point = Point(params, "point");
        const auto yaw = Num(params, "yaw"), pitch = Num(params, "pitch");
        auto fov = Num(params, "fov");
        if (fov && (*fov < 5.0f || *fov > 120.0f)) return {{"error", "fov must be 5 to 120"}};
        for (const auto& p : { pos, point })
            if (p && std::max({ std::fabs(p->x), std::fabs(p->y), std::fabs(p->z) }) > 1.0e7f) return {{"error", "That place is outside any world"}};
        for (const char* key : { "distance", "height", "angle" })
            if (const auto v = Num(params, key); v && std::fabs(*v) > 100000.0f) return {{"error", std::string(key) + " is too large"}};
        const bool hidePlayer = params.value("hidePlayer", true), hideHud = params.value("hideHud", true), freeze = params.value("freeze", false);
        const bool exact = params.value("exact", false);

        if (part == "head" && !fov && !pos) fov = std::min(45.0f, cam->worldFOV);   // up close the game's wide view distorts a face

        RE::TESObjectREFR* ref = nullptr;
        if (const auto id = params.value("refId", std::string()); !id.empty()) {
            if (point) return {{"error", "Give refId or point, not both"}};
            RE::TESForm* form = nullptr;
            try { form = id == "player" ? player : RE::TESForm::LookupByID(Helpers::ParseFormId(id)); } catch (...) {}
            ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
            if (!ref) return {{"error", "Reference not found: " + id}};
        }
        // the body is drawn again only some frames after third person begins, so the caller waits and asks once more
        if (ref == player && !g.wasFirst) {
            if (cam->IsInFreeCameraMode() && g.active) {
                auto* main = RE::Main::GetSingleton();
                const bool frozen = main && main->freezeTime;
                cam->ToggleFreeCameraMode(false);
                if (frozen) main->freezeTime = true;   // the toggle clears it
                g.active = false;
            }
            if (cam->IsInFirstPerson()) {
                cam->ForceThirdPerson();
                g.wasFirst = true;
                return {{"again", true}};
            }
        }
        std::optional<Subject> s;
        if (ref) {
            s = Measure(ref, part);
            if (!s) return {{"error", ref->Get3D(false) ? "This reference has no head to aim at (use part=whole)" : "This reference has no 3D loaded: it is disabled or too far away"}};
        } else if (point) {
            s = Subject{ *point, 64.0f, 64.0f, 0.0f };
        }
        if (!s && !(pos && yaw)) return {{"error", "Give refId or point, or an exact pose (pos, yaw and pitch)"}};
        if (s && pos && s->aim.GetDistance(*pos) < 1.0f) return {{"error", "pos is the point to look at"}};

        json out;
        RE::NiPoint3 eye;
        float useYaw = 0.0f, usePitch = 0.0f;   // engine sense: yaw clockwise from north, pitch positive looks down
        View seen;
        g.showPlayer = !hidePlayer || ref == player;
        if (s) CollectBodies(ref, s->aim);
        if (pos) {
            eye = *pos;
            if (s) seen = Look(eye, *s, ref);
        } else {
            // how far back the whole subject fits, from the picture's real half-angles
            const auto& fr = view->GetRuntimeData2().viewFrustum;
            float tanX = std::fabs(fr.fRight), tanY = std::fabs(fr.fTop);
            if (!(tanX > 0.05f && tanX < 5.0f && tanY > 0.05f && tanY < 5.0f)) { tanX = 0.9f; tanY = 0.5f; }
            // the picture still has the last aim's FOV; this one gets the asked FOV, or the player's own back
            if (const float next = fov ? *fov : g.fov; next > 1.0f && cam->worldFOV > 1.0f) {
                const float ratio = std::tan(next / kDeg * 0.5f) / std::tan(cam->worldFOV / kDeg * 0.5f);
                tanX *= ratio;
                tanY *= ratio;
            }
            const float fit = std::max(s->halfHeight / tanY, s->halfWidth / tanX) * 1.15f + std::min(s->halfWidth, s->halfHeight);
            const float asked = Num(params, "distance").value_or(0.0f);
            const float dist = asked > 0.0f ? asked : std::clamp(fit, 24.0f, 12000.0f);
            const float angle = Num(params, "angle").value_or(0.0f) / kDeg;
            const float height = Num(params, "height").value_or(0.0f);

            auto place = [&](float turn, float lift, float d) {
                const float h = s->heading + angle + turn;
                const float up = std::clamp(height + lift * d, -d * 0.98f, d * 0.98f);
                const float flat = std::sqrt(d * d - up * up);
                return s->aim + RE::NiPoint3{ std::sin(h) * flat, std::cos(h) * flat, up };
            };
            eye = place(0.0f, 0.0f, dist);
            auto look = [&](const RE::NiPoint3& e) {
                if (LandAt(e) > e.z - 8.0f) return View{ 7, { true, 0 } };   // under the ground
                return Look(e, *s, ref);
            };
            seen = look(eye);
            if (seen.hidden > 0 && !exact) {
                // the clearest view, and among equals the smallest change: turn first, then rise, then come closer
                const View first = seen;
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);   // the game stands still meanwhile
                bool cut = false;
                float turned = 0.0f, raised = 0.0f, nearer = 1.0f;
                for (float d : { 1.0f, 0.7f, 0.45f }) {
                    if (d < 1.0f && asked > 0.0f) break;   // the caller's distance is kept
                    for (float lift : { 0.0f, 0.35f, 0.7f }) {
                        for (int step = 0; step < 24 && seen.hidden > 0 && !cut; ++step) {   // 0, 15, -15, 30, ... 180
                            if (step == 0 && lift == 0.0f && d == 1.0f) continue;   // seen already
                            cut = std::chrono::steady_clock::now() > until;
                            const float turn = static_cast<float>((step + 1) / 2 * (step % 2 ? 15 : -15));
                            const auto e = place(turn / kDeg, lift, dist * d);
                            const View v = look(e);
                            if (v.hidden >= seen.hidden) continue;
                            seen = v;
                            eye = e;
                            turned = turn;
                            raised = lift;
                            nearer = d;
                        }
                    }
                }
                if (cut) out["searchCut"] = "the search for a clear view took too long; this is the best seen so far";
                if (turned != 0.0f || raised != 0.0f || nearer != 1.0f) {
                    out["movedFor"] = first.block.ref ? json(Hex(first.block.ref)) : json("landscape or unknown");
                    if (turned != 0.0f) out["turnedDeg"] = turned;
                    if (raised != 0.0f) out["raised"] = true;
                    if (nearer != 1.0f) out["closer"] = true;
                }
            }
        }
        if (s) {
            const RE::NiPoint3 to = s->aim - eye;
            useYaw = std::atan2(to.x, to.y);
            usePitch = -std::atan2(to.z, std::hypot(to.x, to.y));
        }
        if (yaw) useYaw = *yaw / kDeg;
        if (pitch) usePitch = *pitch / kDeg;
        useYaw = std::fmod(useYaw + 2.0f * kPi, 2.0f * kPi);

        // from here on it changes things
        auto* main = RE::Main::GetSingleton();
        if (!cam->IsInFreeCameraMode()) {
            const bool frozen = main && main->freezeTime;
            if (!g.froze) g.wasFrozen = frozen;
            cam->ToggleFreeCameraMode(false);
            if (!cam->IsInFreeCameraMode()) return {{"error", "The game did not switch to the free camera"}};
            g.active = true;
            if (main && frozen) main->freezeTime = true;   // the toggle cleared it
        }
        g.eye = eye;
        free->translation = eye;
        free->rotation.x = usePitch;
        free->rotation.y = useYaw;
        free->zUpDown.x = free->zUpDown.y = 0.0f;
        free->verticalDirection = 0;
        if (fov) {
            if (g.fov <= 0.0f) g.fov = cam->worldFOV;
            cam->worldFOV = g.setFov = *fov;
        } else if (g.fov > 0.0f) {
            cam->worldFOV = g.fov;
            g.fov = 0.0f;
        }
        if (main && (freeze || g.froze)) {
            main->freezeTime = freeze || g.wasFrozen;
            g.froze = freeze;
        }
        if (hideHud && !g.hudHidden && ui->IsShowingMenus()) {
            ui->ShowMenus(false);
            g.hudHidden = true;
        } else if (!hideHud && g.hudHidden) {
            ui->ShowMenus(true);
            g.hudHidden = false;
        }
        ShowPlayer();
        if (hidePlayer && ref != player) {
            if (auto* body = player->Get3D(false); body && !body->GetAppCulled()) {
                body->SetAppCulled(true);
                g.hidden.reset(body);
            }
        }
        g.target = ref ? ref->GetFormID() : 0;
        g.part = part;
        g.aim = s ? std::optional(s->aim) : std::nullopt;
        if (s) out["distance"] = R(eye.GetDistance(s->aim), 10.0);
        if (player->AsActorState()->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal)
            out["note"] = "the player is using furniture: the free camera takes them out of it, and a crafting menu may not open";
        if (ui->GameIsPaused()) out["warning"] = "The game is paused by a menu: the camera moves when it closes";
        out["asked"] = {{"pos", Vec(eye)}, {"yaw", R(useYaw * kDeg)}, {"pitch", R(usePitch * kDeg)}};
        return out;
    }

    }

    // An aim that fails after it began (the player's body on the second look) leaves nothing changed.
    json Aim(const json& params) {
        json r;
        try { r = AimNow(params); } catch (const json::exception& e) { r = {{"error", std::string("Wrong kind of value: ") + e.what()}}; }
        if (r.contains("error") && !g.active) OnLeaveGame();
        return r;
    }

    json Report() {
        auto* cam = RE::PlayerCamera::GetSingleton();
        auto* view = RE::Main::WorldRootCamera();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!cam || !cam->currentState || !view || !player) return {{"error", "No game is loaded, or the camera is not ready"}};
        const RE::NiPoint3 at = view->world.translate;
        const RE::NiPoint3 dir = view->world.rotate * RE::NiPoint3{ 1.0f, 0.0f, 0.0f };   // cameras look down their own +X
        const float yaw = std::fmod(std::atan2(dir.x, dir.y) + 2.0f * kPi, 2.0f * kPi);
        json out = {{"freeCamera", cam->IsInFreeCameraMode()}, {"pos", Vec(at)}, {"yaw", R(yaw * kDeg)},
                    {"pitch", R(-std::atan2(dir.z, std::hypot(dir.x, dir.y)) * kDeg)}, {"fov", R(cam->worldFOV)},
                    {"playerDistance", R(at.GetDistance(player->GetPosition()), 10.0)}, {"frozen", g.froze}, {"hudHidden", g.hudHidden}};
        if (g.active && at.GetDistance(player->GetPosition()) > 12000.0f)
            out["warning"] = "The camera is far from the player, where little is loaded: aim again after a teleport";
        if (g.active && at.GetDistance(g.eye) > 5.0f) out["notThere"] = "The camera is not where it was put (a paused game moves it later; a key or tfc moves it too)";
        if (!g.active || !g.aim) return out;
        RE::NiPoint3 aim = *g.aim;
        json t;
        std::optional<Subject> subject = Subject{ aim, 64.0f, 64.0f, 0.0f };
        RE::TESObjectREFR* seen = nullptr;
        if (g.target) {
            t["refId"] = Hex(g.target);
            auto* form = RE::TESForm::LookupByID(g.target);
            auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
            auto now = ref ? Measure(ref, g.part) : std::nullopt;
            if (ref && ref->IsDisabled()) now.reset();
            subject = now;
            seen = ref;
            if (!now) t["gone"] = true;
            else {
                if (const float moved = now->aim.GetDistance(aim); moved > 1.0f) t["movedSinceAim"] = R(moved, 10.0);
                aim = now->aim;
            }
        }
        if (!subject) {   // disabled or unloaded: its old place is no target
            t["onScreen"] = false;
            out["target"] = std::move(t);
            out["view"] = "gone";
            return out;
        }
        // taken from where the camera is now, not from where it was asked to go
        CollectBodies(seen, aim);
        const View v = Look(at, *subject, seen);
        out["view"] = v.hidden ? (v.hidden <= 2 ? "partly hidden" : "mostly hidden") : v.unknown ? "unknown: no collision is loaded here" : "clear";
        if (v.hidden) out["blockedBy"] = v.block.ref ? json(Hex(v.block.ref)) : json("landscape or unknown");
        t["aim"] = Vec(aim);
        const auto& m = view->GetRuntimeData().worldToCam;
        const float w = m[3][0] * aim.x + m[3][1] * aim.y + m[3][2] * aim.z + m[3][3];
        if (w > std::max(view->GetRuntimeData2().viewFrustum.fNear, 1e-4f)) {
            const float x = ((m[0][0] * aim.x + m[0][1] * aim.y + m[0][2] * aim.z + m[0][3]) / w + 1.0f) * 0.5f;
            const float y = 1.0f - ((m[1][0] * aim.x + m[1][1] * aim.y + m[1][2] * aim.z + m[1][3]) / w + 1.0f) * 0.5f;
            t["screen"] = { R(x, 1000.0), R(y, 1000.0) };
            t["onScreen"] = x >= 0.0f && x <= 1.0f && y >= 0.0f && y <= 1.0f;
        } else {
            t["onScreen"] = false;
        }
        out["target"] = std::move(t);
        return out;
    }
}
