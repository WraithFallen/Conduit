#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <vector>

// Where two sets of triangles come nearest, over their whole surfaces (in double: world coordinates reach 200,000). No game types, so test/test_tools.cpp can try the cases of.
namespace Conduit::TriGap {
    struct V { double x = 0, y = 0, z = 0; };
    inline V operator+(V a, V b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
    inline V operator-(V a, V b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
    inline V operator*(V a, double f) { return {a.x * f, a.y * f, a.z * f}; }
    inline double Dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    inline V Cross(V a, V b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
    inline double Dist2(V a, V b) { const V d = a - b; return Dot(d, d); }
    struct Tri { V p[3]; };

    inline V OnSegment(V p, V a, V b) {
        const V d = b - a;
        const double len = Dot(d, d);
        return a + d * (len > 0 ? std::clamp(Dot(p - a, d) / len, 0.0, 1.0) : 0.0);
    }

    // The nearest point of a triangle to p; a flat one (no area) is its three edges
    inline V OnTriangle(V p, const Tri& t) {
        const V n = Cross(t.p[1] - t.p[0], t.p[2] - t.p[0]);
        if (const double nn = Dot(n, n); nn > 0) {
            const V q = p - n * (Dot(p - t.p[0], n) / nn);
            bool in = true;
            for (int i = 0; i < 3 && in; ++i) in = Dot(Cross(t.p[(i + 1) % 3] - t.p[i], q - t.p[i]), n) >= 0;
            if (in) return q;
        }
        V best = t.p[0];
        double d = std::numeric_limits<double>::max();
        for (int i = 0; i < 3; ++i) {
            const V q = OnSegment(p, t.p[i], t.p[(i + 1) % 3]);
            if (const double x = Dist2(p, q); x < d) d = x, best = q;
        }
        return best;
    }

    struct Pair { double d2 = std::numeric_limits<double>::max(); V p, q; std::uint32_t a = 0, b = 0; };

    inline void Take(Pair& best, V p, V q) { if (const double d = Dist2(p, q); d < best.d2) best.d2 = d, best.p = p, best.q = q; }

    inline void Segments(Pair& best, V a, V b, V c, V d) {   // the crossing point of two edges; their ends are tried by Triangles
        const V u = b - a, v = d - c, w = a - c;
        const double uu = Dot(u, u), uv = Dot(u, v), vv = Dot(v, v), uw = Dot(u, w), vw = Dot(v, w), den = uu * vv - uv * uv;
        if (den <= 1e-14 * uu * vv) return;                  // parallel: an end is as near as any
        const double s = (uv * vw - vv * uw) / den, t = (uu * vw - uv * uw) / den;
        if (s >= 0 && s <= 1 && t >= 0 && t <= 1) Take(best, a + u * s, c + v * t);
    }

    inline Pair Triangles(const Tri& a, const Tri& b) {
        Pair best;
        for (int i = 0; i < 3; ++i) {
            Take(best, a.p[i], OnTriangle(a.p[i], b));
            Take(best, OnTriangle(b.p[i], a), b.p[i]);
            for (int j = 0; j < 3; ++j) Segments(best, a.p[i], a.p[(i + 1) % 3], b.p[j], b.p[(j + 1) % 3]);
        }
        // one goes through the other: an edge crosses the face
        const auto through = [&](const Tri& e, const Tri& f) {
            const V n = Cross(f.p[1] - f.p[0], f.p[2] - f.p[0]);
            for (int i = 0; i < 3; ++i) {
                const V p = e.p[i], q = e.p[(i + 1) % 3];
                const double x = Dot(p - f.p[0], n), y = Dot(q - f.p[0], n);
                if ((x > 0) == (y > 0) || x == y) continue;
                const V m = p + (q - p) * (x / (x - y));
                bool in = true;
                for (int k = 0; k < 3 && in; ++k) in = Dot(Cross(f.p[(k + 1) % 3] - f.p[k], m - f.p[k]), n) >= 0;
                if (in) Take(best, m, m);
            }
        };
        through(a, b);
        through(b, a);
        return best;
    }

    // Boxes in boxes over one set; the other set asks it, each time looking only where something nearer could be.
    class Tree {
        struct Node { V lo, hi; std::uint32_t first, count, right; };   // count 0: children at this + 1 and right
        const std::vector<Tri>& m_t;
        std::vector<std::uint32_t> m_order;
        std::vector<Node> m_nodes;

        std::uint32_t Build(std::uint32_t first, std::uint32_t count) {
            constexpr double kMax = std::numeric_limits<double>::max();
            Node n{{kMax, kMax, kMax}, {-kMax, -kMax, -kMax}, first, count, 0};
            for (std::uint32_t i = first; i < first + count; ++i)
                for (const V p : m_t[m_order[i]].p) {
                    n.lo = {std::min(n.lo.x, p.x), std::min(n.lo.y, p.y), std::min(n.lo.z, p.z)};
                    n.hi = {std::max(n.hi.x, p.x), std::max(n.hi.y, p.y), std::max(n.hi.z, p.z)};
                }
            const auto at = static_cast<std::uint32_t>(m_nodes.size());
            m_nodes.push_back(n);
            if (count <= 4) return at;
            const V s = n.hi - n.lo;
            double V::*axis = s.x >= s.y && s.x >= s.z ? &V::x : s.y >= s.z ? &V::y : &V::z;
            const auto mid = [&](std::uint32_t t) { return m_t[t].p[0].*axis + m_t[t].p[1].*axis + m_t[t].p[2].*axis; };
            const auto half = count / 2;
            const auto b = m_order.begin() + first;
            std::nth_element(b, b + half, b + count, [&](auto x, auto y) { return mid(x) < mid(y); });
            m_nodes[at].count = 0;
            Build(first, half);
            const auto right = Build(first + half, count - half);
            m_nodes[at].right = right;
            return at;
        }
        static double Apart2(const Node& n, V lo, V hi) {
            const auto d = [](double al, double ah, double bl, double bh) { return std::max({0.0, bl - ah, al - bh}); };
            const V v{d(n.lo.x, n.hi.x, lo.x, hi.x), d(n.lo.y, n.hi.y, lo.y, hi.y), d(n.lo.z, n.hi.z, lo.z, hi.z)};
            return Dot(v, v);
        }

    public:
        explicit Tree(const std::vector<Tri>& t) : m_t(t), m_order(t.size()) {
            std::iota(m_order.begin(), m_order.end(), 0u);
            if (!t.empty()) Build(0, static_cast<std::uint32_t>(t.size()));
        }
        void Ask(const Tri& t, std::uint32_t name, Pair& best) const {
            if (m_nodes.empty()) return;
            const V lo{std::min({t.p[0].x, t.p[1].x, t.p[2].x}), std::min({t.p[0].y, t.p[1].y, t.p[2].y}), std::min({t.p[0].z, t.p[1].z, t.p[2].z})};
            const V hi{std::max({t.p[0].x, t.p[1].x, t.p[2].x}), std::max({t.p[0].y, t.p[1].y, t.p[2].y}), std::max({t.p[0].z, t.p[1].z, t.p[2].z})};
            std::uint32_t todo[64];
            int n = 0;
            todo[n++] = 0;
            while (n) {
                const auto at = todo[--n];
                const auto& x = m_nodes[at];
                if (Apart2(x, lo, hi) >= best.d2) continue;
                if (!x.count) {
                    const bool leftFirst = Apart2(m_nodes[at + 1], lo, hi) <= Apart2(m_nodes[x.right], lo, hi);
                    todo[n++] = leftFirst ? x.right : at + 1;
                    todo[n++] = leftFirst ? at + 1 : x.right;
                    continue;
                }
                for (std::uint32_t i = x.first; i < x.first + x.count; ++i)
                    if (Pair p = Triangles(t, m_t[m_order[i]]); p.d2 < best.d2) { p.a = name; p.b = m_order[i]; best = p; }
            }
        }
    };

    // a / b in the answer are places in the two lists; d2 stays at its largest when a list is empty
    inline Pair Nearest(const std::vector<Tri>& a, const std::vector<Tri>& b) {
        Pair best;
        const Tree tree(b);
        for (std::uint32_t i = 0; i < a.size(); ++i) tree.Ask(a[i], i, best);
        return best;
    }

    // Everything that can get to `goal`. out(t, i): where step i of t leads, or below 0.
    template <class Out>
    std::vector<std::uint8_t> CanReach(std::uint32_t goal, std::uint32_t count, int steps, Out&& out) {
        std::vector<std::uint32_t> start(count + 1), from;
        for (int pass = 0; pass < 2; ++pass) {   // counted, then filled: who leads to t
            for (std::uint32_t t = 0; t < count; ++t)
                for (int i = 0; i < steps; ++i)
                    if (const std::int64_t to = out(t, i); to >= 0) { if (pass) from[--start[static_cast<std::size_t>(to)]] = t; else ++start[static_cast<std::size_t>(to)]; }
            if (!pass) { std::partial_sum(start.begin(), start.end(), start.begin()); from.resize(start.back()); }
        }
        std::vector<std::uint8_t> in(count);
        std::vector<std::uint32_t> todo{goal};
        in[goal] = 1;
        while (!todo.empty()) {
            const auto t = todo.back();
            todo.pop_back();
            for (auto i = start[t]; i < start[t + 1]; ++i) if (!in[from[i]]) { in[from[i]] = 1; todo.push_back(from[i]); }
        }
        return in;
    }
}
