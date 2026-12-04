#include "Dimension/Modeling/EditableMesh.h"
#include "Dimension/Modeling/Modifiers.h"
#include "Dimension/Modeling/Rig.h"
#include "Dimension/Modeling/Curves.h"
#include "Dimension/Core/Log.h"
#include <algorithm>
#include <cstring>
#include <cmath>
#include <fstream>
#include <numeric>
#include <set>
#include <unordered_set>

namespace Dimension::Modeling
{
    using json = nlohmann::json;

    bool EditableMesh::HasColors() const
    {
        for (const Face& f : Faces)
            for (uint32_t c : f.Colors)
                if (c != 0xFFFFFFFFu && f.Colors.size() == f.Verts.size()) return true;
        return false;
    }

    uint32_t EditableMesh::AddVertex(const glm::vec3& p, uint8_t flags)
    {
        Positions.push_back(p);
        VertFlags.push_back(flags);
        if (!Weights.empty()) Weights.emplace_back();
        if (!Mask.empty()) Mask.push_back(0.0f);
        for (ShapeKey& k : ShapeKeys) k.Positions.push_back(p); // (a new vertex is where it is in every shape)
        return (uint32_t)Positions.size() - 1;
    }

    uint32_t EditableMesh::AddFace(std::vector<uint32_t> verts, std::vector<glm::vec2> uvs, int32_t material, bool smooth)
    {
        Face f;
        uvs.resize(verts.size(), glm::vec2(0.0f));
        f.Verts = std::move(verts);
        f.UVs = std::move(uvs);
        f.Material = material;
        f.Smooth = smooth;
        Faces.push_back(std::move(f));
        Changed();
        return (uint32_t)Faces.size() - 1;
    }

    void EditableMesh::AddLooseEdge(uint32_t a, uint32_t b)
    {
        if (a == b) return;
        EdgeKey k = MakeEdgeKey(a, b);
        if (Topo().EdgeIndex.contains(k)) return;
        LooseEdges.push_back(k);
        Changed();
    }

    uint32_t EditableMesh::Append(const EditableMesh& other)
    {
        uint32_t base = VertexCount();
        // Per vertex data first (sized against the vertices before).
        if (!Mask.empty() || other.Mask.size() == other.VertexCount())
        {
            Mask.resize(base, 0.0f);
            if (other.Mask.size() == other.VertexCount()) Mask.insert(Mask.end(), other.Mask.begin(), other.Mask.end());
            else Mask.resize(base + other.VertexCount(), 0.0f);
        }
        for (ShapeKey& k : ShapeKeys)
        {
            // The other mesh's same-named shape, else its basis.
            const ShapeKey* match = nullptr;
            for (const ShapeKey& o : other.ShapeKeys)
                if (o.Name == k.Name && o.Positions.size() == other.VertexCount()) match = &o;
            const auto& src = match ? match->Positions : other.Positions;
            k.Positions.insert(k.Positions.end(), src.begin(), src.end());
        }
        if (!Weights.empty() || !other.Weights.empty())
        {
            Weights.resize(base);
            // Bones by name (missing ones added).
            std::vector<int> boneMap(other.Bones.size(), -1);
            std::vector<uint8_t> added(other.Bones.size(), 0);
            for (size_t b = 0; b < other.Bones.size(); ++b)
            {
                int found = Rig::FindBone(*this, other.Bones[b].Name);
                added[b] = found < 0;
                boneMap[b] = found >= 0 ? found : Rig::AddBone(*this, other.Bones[b].Name, other.Bones[b].Head, other.Bones[b].Tail);
            }
            for (size_t b = 0; b < other.Bones.size(); ++b)
                if (added[b] && other.Bones[b].Parent >= 0 && other.Bones[b].Parent < (int)other.Bones.size())
                    Bones[(size_t)boneMap[b]].Parent = boneMap[(size_t)other.Bones[b].Parent];
            for (uint32_t v = 0; v < other.VertexCount(); ++v)
            {
                std::vector<VertexWeight> list;
                if (v < other.Weights.size())
                    for (const VertexWeight& w : other.Weights[v])
                        if (w.Bone < boneMap.size()) list.push_back({ (uint16_t)boneMap[w.Bone], w.Weight });
                Weights.push_back(std::move(list));
            }
        }
        Positions.insert(Positions.end(), other.Positions.begin(), other.Positions.end());
        VertFlags.insert(VertFlags.end(), other.VertFlags.begin(), other.VertFlags.end());
        // The other mesh's slots map onto this one's by name.
        std::vector<int32_t> slotMap(std::max<size_t>(1, other.MaterialSlots.size()), 0);
        for (size_t i = 0; i < other.MaterialSlots.size(); ++i)
        {
            auto it = std::find_if(MaterialSlots.begin(), MaterialSlots.end(), [&](const MaterialSlot& m) { return m.Name == other.MaterialSlots[i].Name; });
            if (it == MaterialSlots.end())
            {
                MaterialSlots.push_back(other.MaterialSlots[i]);
                it = MaterialSlots.end() - 1;
            }
            slotMap[i] = (int32_t)(it - MaterialSlots.begin());
        }
        for (Face f : other.Faces)
        {
            for (uint32_t& v : f.Verts) v += base;
            f.Material = f.Material >= 0 && f.Material < (int32_t)slotMap.size() ? slotMap[f.Material] : 0;
            Faces.push_back(std::move(f));
        }
        for (EdgeKey k : other.LooseEdges) LooseEdges.push_back(MakeEdgeKey(EdgeA(k) + base, EdgeB(k) + base));
        for (auto& [k, d] : other.EdgeAttrs) EdgeAttrs[MakeEdgeKey(EdgeA(k) + base, EdgeB(k) + base)] = d;
        Changed();
        return base;
    }

    const Topology& EditableMesh::Topo() const
    {
        // (built again when vertices or faces were added without Changed(): stale lists would be too short)
        if (m_Topology && m_Topology->VertFaces.size() == Positions.size() && m_Topology->FaceEdges.size() == Faces.size()) return *m_Topology;
        auto t = std::make_shared<Topology>();
        t->VertFaces.resize(Positions.size());
        t->VertEdges.resize(Positions.size());
        t->FaceEdges.resize(Faces.size());
        auto edge = [&](uint32_t a, uint32_t b) -> uint32_t {
            EdgeKey k = MakeEdgeKey(a, b);
            auto [it, inserted] = t->EdgeIndex.try_emplace(k, (uint32_t)t->Edges.size());
            if (inserted)
            {
                t->Edges.push_back(k);
                t->EdgeFaces.emplace_back();
                t->VertEdges[a].push_back(it->second);
                t->VertEdges[b].push_back(it->second);
            }
            return it->second;
        };
        for (uint32_t f = 0; f < Faces.size(); ++f)
        {
            const auto& verts = Faces[f].Verts;
            size_t n = verts.size();
            t->FaceEdges[f].resize(n);
            for (size_t i = 0; i < n; ++i)
            {
                uint32_t a = verts[i], b = verts[(i + 1) % n];
                auto& vf = t->VertFaces[a];
                if (vf.empty() || vf.back() != f) vf.push_back(f);
                if (a == b) continue;
                uint32_t e = edge(a, b);
                t->FaceEdges[f][i] = e;
                auto& ef = t->EdgeFaces[e];
                if (ef.empty() || ef.back() != f) ef.push_back(f);
            }
        }
        for (EdgeKey k : LooseEdges)
            if (EdgeA(k) < Positions.size() && EdgeB(k) < Positions.size() && EdgeA(k) != EdgeB(k)) edge(EdgeA(k), EdgeB(k));
        m_Topology = t;
        return *t;
    }

    EdgeData EditableMesh::GetEdge(EdgeKey k) const
    {
        auto it = EdgeAttrs.find(k);
        return it == EdgeAttrs.end() ? EdgeData{} : it->second;
    }

    void EditableMesh::SetEdgeFlag(EdgeKey k, ElementFlag flag, bool on)
    {
        if (!on)
        {
            auto it = EdgeAttrs.find(k);
            if (it == EdgeAttrs.end()) return;
            it->second.Flags &= ~flag;
            if (it->second.IsDefault()) EdgeAttrs.erase(it);
            return;
        }
        EdgeAttrs[k].Flags |= flag;
    }

    void EditableMesh::PruneEdgeAttrs()
    {
        const Topology& t = Topo();
        for (auto it = EdgeAttrs.begin(); it != EdgeAttrs.end();)
            if (it->second.IsDefault() || !t.EdgeIndex.contains(it->first)) it = EdgeAttrs.erase(it);
            else ++it;
    }

    glm::vec3 EditableMesh::FaceNormal(uint32_t f) const
    {
        const auto& v = Faces[f].Verts;
        glm::vec3 n(0.0f);
        for (size_t i = 0, c = v.size(); i < c; ++i)
        {
            const glm::vec3& a = Positions[v[i]];
            const glm::vec3& b = Positions[v[(i + 1) % c]];
            n += glm::vec3((a.y - b.y) * (a.z + b.z), (a.z - b.z) * (a.x + b.x), (a.x - b.x) * (a.y + b.y));
        }
        float len = glm::length(n);
        return len > 1e-20f ? n / len : glm::vec3(0.0f);
    }

    glm::vec3 EditableMesh::FaceCenter(uint32_t f) const
    {
        const auto& v = Faces[f].Verts;
        glm::vec3 c(0.0f);
        for (uint32_t i : v) c += Positions[i];
        return v.empty() ? c : c / (float)v.size();
    }

    float EditableMesh::FaceArea(uint32_t f) const
    {
        const auto& v = Faces[f].Verts;
        glm::vec3 n(0.0f);
        for (size_t i = 0, c = v.size(); i < c; ++i) n += glm::cross(Positions[v[i]], Positions[v[(i + 1) % c]]);
        return glm::length(n) * 0.5f;
    }

    AABB EditableMesh::Bounds() const
    {
        AABB b;
        if (Positions.empty()) return b;
        b.Min = b.Max = Positions[0];
        for (const auto& p : Positions)
        {
            b.Min = glm::min(b.Min, p);
            b.Max = glm::max(b.Max, p);
        }
        return b;
    }

    namespace
    {
        float Cross2(const glm::vec2& a, const glm::vec2& b, const glm::vec2& c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); }

        bool InTriangle(const glm::vec2& p, const glm::vec2& a, const glm::vec2& b, const glm::vec2& c)
        {
            float d1 = Cross2(a, b, p), d2 = Cross2(b, c, p), d3 = Cross2(c, a, p);
            return d1 >= 0.0f && d2 >= 0.0f && d3 >= 0.0f;
        }
    }

    void EditableMesh::TriangulateFace(uint32_t f, std::vector<uint32_t>& out) const
    {
        const auto& verts = Faces[f].Verts;
        uint32_t n = (uint32_t)verts.size();
        if (n < 3) return;
        if (n == 3)
        {
            out.insert(out.end(), { 0u, 1u, 2u });
            return;
        }
        // The polygon in its own plane (counter-clockwise there).
        glm::vec3 normal = FaceNormal(f);
        if (normal == glm::vec3(0.0f))
        {
            for (uint32_t i = 1; i + 1 < n; ++i) out.insert(out.end(), { 0u, i, i + 1 }); // degenerate: a fan
            return;
        }
        glm::vec3 u = std::abs(normal.x) < 0.9f ? glm::normalize(glm::cross(normal, glm::vec3(1, 0, 0))) : glm::normalize(glm::cross(normal, glm::vec3(0, 1, 0)));
        glm::vec3 w = glm::cross(normal, u);
        std::vector<glm::vec2> p(n);
        for (uint32_t i = 0; i < n; ++i) p[i] = { glm::dot(Positions[verts[i]], u), glm::dot(Positions[verts[i]], w) };
        // (u, w, normal) is right-handed, so counter-clockwise around the normal is counter-clockwise in (u, w).

        if (n == 4)
        {
            // Split along the shorter diagonal when both halves are proper triangles (convex quads), else where it works.
            bool okA = Cross2(p[0], p[1], p[2]) > 0.0f && Cross2(p[0], p[2], p[3]) > 0.0f; // diagonal 0-2
            bool okB = Cross2(p[1], p[2], p[3]) > 0.0f && Cross2(p[1], p[3], p[0]) > 0.0f; // diagonal 1-3
            float dA = glm::distance(Positions[verts[0]], Positions[verts[2]]), dB = glm::distance(Positions[verts[1]], Positions[verts[3]]);
            if (okB && (!okA || dB < dA * 0.9999f)) out.insert(out.end(), { 1u, 2u, 3u, 1u, 3u, 0u });
            else out.insert(out.end(), { 0u, 1u, 2u, 0u, 2u, 3u });
            return;
        }

        std::vector<uint32_t> ring(n);
        std::iota(ring.begin(), ring.end(), 0u);
        while (ring.size() > 3)
        {
            size_t m = ring.size();
            bool clipped = false;
            for (size_t i = 0; i < m && !clipped; ++i)
            {
                uint32_t a = ring[(i + m - 1) % m], b = ring[i], c = ring[(i + 1) % m];
                if (Cross2(p[a], p[b], p[c]) <= 1e-12f) continue; // reflex or flat corner: not an ear
                bool empty = true;
                for (size_t k = 0; k < m && empty; ++k)
                {
                    uint32_t q = ring[k];
                    if (q == a || q == b || q == c) continue;
                    if (p[q] == p[a] || p[q] == p[b] || p[q] == p[c]) continue;
                    if (InTriangle(p[q], p[a], p[b], p[c])) empty = false;
                }
                if (!empty) continue;
                out.insert(out.end(), { a, b, c });
                ring.erase(ring.begin() + (ptrdiff_t)i);
                clipped = true;
            }
            if (!clipped)
            {
                // Self-intersecting or degenerate: cut the first corner anyway.
                out.insert(out.end(), { ring[m - 1], ring[0], ring[1] });
                ring.erase(ring.begin());
            }
        }
        out.insert(out.end(), { ring[0], ring[1], ring[2] });
    }

    namespace
    {
        float CornerAngle(const EditableMesh& m, uint32_t f, size_t corner)
        {
            const auto& v = m.Faces[f].Verts;
            size_t n = v.size();
            glm::vec3 p = m.Positions[v[corner]];
            glm::vec3 a = m.Positions[v[(corner + n - 1) % n]] - p, b = m.Positions[v[(corner + 1) % n]] - p;
            float la = glm::length(a), lb = glm::length(b);
            if (la < 1e-12f || lb < 1e-12f) return 0.0f;
            return std::acos(std::clamp(glm::dot(a, b) / (la * lb), -1.0f, 1.0f));
        }

        struct CornerKey
        {
            uint32_t Vert, NormalId, U, V, Color;
            bool operator==(const CornerKey&) const = default;
        };
        struct CornerHash
        {
            size_t operator()(const CornerKey& k) const
            {
                uint64_t h = (uint64_t)k.Vert * 0x9E3779B97F4A7C15ull;
                h ^= (uint64_t)k.NormalId + 0x7F4A7C15ull + (h << 6) + (h >> 2);
                h ^= ((uint64_t)k.U << 32 | k.V) + 0x9E3779B9ull + (h << 6) + (h >> 2);
                h ^= (uint64_t)k.Color * 0xC2B2AE3D27D4EB4Full + (h << 6) + (h >> 2);
                return (size_t)h;
            }
        };
        uint32_t Bits(float f)
        {
            uint32_t u;
            std::memcpy(&u, &f, 4);
            return u;
        }
    }

    EditableMesh EditableMesh::Canonical() const
    {
        EditableMesh c = *this;
        Rig::SetEditedShape(c, -1);
        return c;
    }

    EditableMesh EditableMesh::WithGenerated() const
    {
        EditableMesh g = EditedShape >= 0 ? Canonical() : *this;
        g.Curves.clear();
        g.Text.Enabled = false;
        if (!Curves.empty()) g.Append(CurveOps::ToMesh(Curves, CurveOptions));
        if (Text.Enabled) g.Append(TextOps::ToMesh(Text));
        g.Changed();
        return g;
    }

    MeshData EditableMesh::ToMeshData(bool applyModifiers) const
    {
        if (HasGenerated()) return WithGenerated().ToMeshData(applyModifiers);
        if (EditedShape >= 0) return Canonical().ToMeshData(applyModifiers);
        if (applyModifiers && HasActiveModifiers())
        {
            // Modifiers make a new mesh: the rig comes along (weights carried over by position), and each shape key is
            // the modifiers run on that shape (kept when it comes out with the same vertices).
            EditableMesh evaluated = EvaluateModifiers(*this);
            if (HasRig())
            {
                evaluated.Bones = Bones;
                evaluated.Actions = Actions;
                evaluated.Weights = Rig::TransferWeights(*this, evaluated);
            }
            for (const ShapeKey& k : ShapeKeys)
            {
                if (k.Positions.size() != Positions.size()) continue;
                EditableMesh shaped = *this;
                shaped.Positions = k.Positions;
                shaped.ShapeKeys.clear();
                shaped.Bones.clear();
                shaped.Weights.clear();
                EditableMesh result = EvaluateModifiers(shaped);
                if (result.VertexCount() == evaluated.VertexCount() && result.FaceCount() == evaluated.FaceCount())
                    evaluated.ShapeKeys.push_back({ k.Name, std::move(result.Positions), k.Value });
                else
                    Log::Warn("Model '{}': shape key '{}' left out (the modifiers give it different topology)", Name, k.Name);
            }
            return evaluated.ToMeshData(false);
        }
        MeshData out;
        out.Name = Name;
        const Topology& t = Topo();
        size_t faceCount = Faces.size();
        std::vector<glm::vec3> fn(faceCount);
        for (uint32_t f = 0; f < faceCount; ++f) fn[f] = FaceNormal(f);

        // Which edges split smooth shading.
        float cosLimit = std::cos(glm::radians(std::clamp(AutoSmoothAngle, 0.0f, 180.0f)));
        std::vector<uint8_t> smoothEdge(t.Edges.size(), 0);
        for (size_t e = 0; e < t.Edges.size(); ++e)
        {
            const auto& ef = t.EdgeFaces[e];
            if (ef.size() < 2) continue;
            if (GetEdge(t.Edges[e]).Sharp) continue;
            bool ok = true;
            for (uint32_t f : ef) ok &= Faces[f].Smooth;
            if (ok && AutoSmooth)
                for (size_t i = 1; i < ef.size(); ++i) ok &= glm::dot(fn[ef[0]], fn[ef[i]]) >= cosLimit - 1e-6f;
            smoothEdge[e] = ok;
        }

        // Per vertex, its smooth faces in groups joined across smooth edges; a group's normal is its faces' normals
        // weighted by their corner angles. groupOf[(vertex, face)] -> normal index.
        std::vector<glm::vec3> normals;
        std::unordered_map<uint64_t, uint32_t> groupOf;
        std::vector<uint32_t> parent;
        for (uint32_t v = 0; v < Positions.size(); ++v)
        {
            const auto& vf = t.VertFaces[v];
            if (vf.empty()) continue;
            parent.resize(vf.size());
            std::iota(parent.begin(), parent.end(), 0u);
            auto find = [&](uint32_t i) {
                while (parent[i] != i) i = parent[i] = parent[parent[i]];
                return i;
            };
            auto local = [&](uint32_t f) -> int {
                for (size_t i = 0; i < vf.size(); ++i)
                    if (vf[i] == f) return (int)i;
                return -1;
            };
            for (uint32_t e : t.VertEdges[v])
            {
                if (!smoothEdge[e]) continue;
                const auto& ef = t.EdgeFaces[e];
                int a = local(ef[0]);
                for (size_t i = 1; i < ef.size(); ++i)
                {
                    int b = local(ef[i]);
                    if (a >= 0 && b >= 0) parent[find((uint32_t)a)] = find((uint32_t)b);
                }
            }
            std::unordered_map<uint32_t, uint32_t> rootNormal;
            for (size_t i = 0; i < vf.size(); ++i)
            {
                uint32_t f = vf[i];
                if (!Faces[f].Smooth) continue;
                uint32_t root = find((uint32_t)i);
                auto [it, inserted] = rootNormal.try_emplace(root, (uint32_t)normals.size());
                if (inserted) normals.push_back(glm::vec3(0.0f));
                const auto& verts = Faces[f].Verts;
                for (size_t c = 0; c < verts.size(); ++c)
                    if (verts[c] == v) normals[it->second] += fn[f] * CornerAngle(*this, f, c);
                groupOf[(uint64_t)v << 32 | f] = it->second;
            }
        }
        for (auto& n : normals)
        {
            float len = glm::length(n);
            n = len > 1e-20f ? n / len : glm::vec3(0, 1, 0);
        }
        uint32_t flatBase = (uint32_t)normals.size(); // flat faces: normal id flatBase + face

        // Corners -> render vertices (shared when vertex, normal and UV match), triangles grouped by material slot.
        size_t slots = std::max<size_t>(1, MaterialSlots.size());
        std::vector<std::vector<uint32_t>> bySlot(slots);
        std::unordered_map<CornerKey, uint32_t, CornerHash> corners;
        std::vector<uint32_t> source; // per render vertex: the vertex it comes from
        std::vector<uint32_t> tri, cornerVertex;
        for (uint32_t f = 0; f < faceCount; ++f)
        {
            const Face& face = Faces[f];
            size_t n = face.Verts.size();
            if (n < 3) continue;
            cornerVertex.resize(n);
            for (size_t c = 0; c < n; ++c)
            {
                uint32_t v = face.Verts[c];
                uint32_t nid = flatBase + f;
                glm::vec3 normal = fn[f];
                if (face.Smooth)
                    if (auto it = groupOf.find((uint64_t)v << 32 | f); it != groupOf.end())
                    {
                        nid = it->second;
                        normal = normals[nid];
                    }
                if (normal == glm::vec3(0.0f)) normal = glm::vec3(0, 1, 0);
                glm::vec2 uv = c < face.UVs.size() ? face.UVs[c] : glm::vec2(0.0f);
                uint32_t color = face.ColorAt(c);
                CornerKey key{ v, nid, Bits(uv.x), Bits(uv.y), color };
                auto [it, inserted] = corners.try_emplace(key, (uint32_t)out.Vertices.size());
                if (inserted)
                {
                    out.Vertices.push_back({ Positions[v], normal, uv, glm::vec4(0.0f), color });
                    source.push_back(v);
                }
                cornerVertex[c] = it->second;
            }
            tri.clear();
            TriangulateFace(f, tri);
            size_t slot = std::clamp<int32_t>(face.Material, 0, (int32_t)slots - 1);
            for (uint32_t c : tri) bySlot[slot].push_back(cornerVertex[c]);
        }
        for (size_t s = 0; s < slots; ++s)
        {
            if (bySlot[s].empty() && slots > 1) continue;
            SubMesh sm;
            sm.IndexOffset = (uint32_t)out.Indices.size();
            sm.IndexCount = (uint32_t)bySlot[s].size();
            sm.MaterialSlot = MaterialSlots.empty() ? -1 : (int32_t)s;
            out.Indices.insert(out.Indices.end(), bySlot[s].begin(), bySlot[s].end());
            out.SubMeshes.push_back(sm);
        }
        for (const auto& slot : MaterialSlots)
        {
            ImportedMaterial m;
            m.Name = slot.Name;
            m.Asset = slot.Material;
            out.Materials.push_back(m);
        }
        // The armature: skeleton, each vertex's four strongest deform bones (none: the first bone), actions as clips.
        if (HasRig())
        {
            out.SkeletonData = Rig::BuildSkeleton(*this);
            out.Skin.resize(out.Vertices.size());
            Rig::SkinLayout layout = Rig::MakeSkinLayout(*this);
            std::vector<VertexWeight> bw;
            for (size_t i = 0; i < out.Vertices.size(); ++i)
            {
                std::vector<VertexWeight> w;
                bw.clear();
                if (source[i] < Weights.size())
                    for (const VertexWeight& x : Weights[source[i]])
                        if (x.Bone < Bones.size() && Bones[x.Bone].Deform && x.Weight > 0.0f) bw.push_back(x);
                // (weights to B-bones go to their segments' joints)
                layout.Joints(Positions[source[i]], bw, w);
                std::sort(w.begin(), w.end(), [](const VertexWeight& a, const VertexWeight& b) { return a.Weight > b.Weight; });
                if (w.size() > 4) w.resize(4);
                float sum = 0.0f;
                for (const VertexWeight& x : w) sum += x.Weight;
                SkinVertex& s = out.Skin[i];
                s.Weights = glm::vec4(0.0f);
                if (w.empty() || sum <= 0.0f)
                {
                    // No weights: the nearest deform bone carries it (as if fully weighted to it).
                    uint32_t nearest = 0;
                    float best = 1e30f;
                    glm::vec3 p = Positions[source[i]];
                    for (size_t b = 0; b < Bones.size(); ++b)
                    {
                        if (!Bones[b].Deform) continue;
                        glm::vec3 a = Bones[b].Head, ab = Bones[b].Tail - Bones[b].Head;
                        float along = glm::dot(ab, ab) > 1e-20f ? std::clamp(glm::dot(p - a, ab) / glm::dot(ab, ab), 0.0f, 1.0f) : 0.0f;
                        float d = glm::length(p - (a + ab * along));
                        if (d < best)
                        {
                            best = d;
                            nearest = (uint32_t)b;
                        }
                    }
                    std::vector<VertexWeight> one{ { (uint16_t)nearest, 1.0f } }, joints;
                    layout.Joints(p, one, joints);
                    for (size_t k = 0; k < joints.size() && k < 4; ++k)
                    {
                        s.Joints[(int)k] = joints[k].Bone;
                        s.Weights[(int)k] = joints[k].Weight;
                    }
                    continue;
                }
                for (size_t k = 0; k < w.size(); ++k)
                {
                    s.Joints[(int)k] = w[k].Bone;
                    s.Weights[(int)k] = w[k].Weight / sum;
                }
            }
            for (const Action& a : Actions)
                if (!a.Keys.empty()) out.Clips.push_back(Rig::ToClip(*this, a));
        }
        // Shape keys: position deltas from the basis, normal deltas from the shape's own shading.
        for (const ShapeKey& k : ShapeKeys)
        {
            if (k.Positions.size() != Positions.size()) continue;
            BlendShape shape;
            shape.Name = k.Name;
            shape.DefaultWeight = k.Value;
            shape.Positions.resize(out.Vertices.size());
            shape.Normals.assign(out.Vertices.size(), glm::vec3(0.0f));
            for (size_t i = 0; i < out.Vertices.size(); ++i) shape.Positions[i] = k.Positions[source[i]] - Positions[source[i]];
            EditableMesh shaped;
            shaped.Positions = k.Positions;
            shaped.VertFlags = VertFlags;
            shaped.Faces = Faces;
            shaped.EdgeAttrs = EdgeAttrs;
            shaped.MaterialSlots = MaterialSlots;
            shaped.AutoSmooth = AutoSmooth;
            shaped.AutoSmoothAngle = AutoSmoothAngle;
            MeshData sd = shaped.ToMeshData(false);
            if (sd.Vertices.size() >= out.Vertices.size())
                for (size_t i = 0; i < out.Vertices.size(); ++i) shape.Normals[i] = sd.Vertices[i].Normal - out.Vertices[i].Normal;
            out.BlendShapes.push_back(std::move(shape));
        }
        out.GenerateTangents();
        return out;
    }

    EditableMesh EditableMesh::FromMeshData(const MeshData& data, bool joinQuads, float weldDistance)
    {
        EditableMesh m;
        m.Name = data.Name;
        // Weld corners at the same position.
        std::vector<uint32_t> remap(data.Vertices.size());
        {
            struct Cell
            {
                int64_t X, Y, Z;
                bool operator==(const Cell&) const = default;
            };
            struct CellHash
            {
                size_t operator()(const Cell& c) const { return (size_t)(c.X * 73856093ll ^ c.Y * 19349663ll ^ c.Z * 83492791ll); }
            };
            std::unordered_map<Cell, uint32_t, CellHash> cells;
            float inv = 1.0f / std::max(weldDistance, 1e-9f);
            for (size_t i = 0; i < data.Vertices.size(); ++i)
            {
                glm::vec3 p = data.Vertices[i].Position;
                Cell c{ (int64_t)std::llround(p.x * inv), (int64_t)std::llround(p.y * inv), (int64_t)std::llround(p.z * inv) };
                auto [it, inserted] = cells.try_emplace(c, m.VertexCount());
                if (inserted) m.AddVertex(p);
                remap[i] = it->second;
            }
        }
        for (const auto& mat : data.Materials) m.MaterialSlots.push_back({ mat.Name.empty() ? "Material" : mat.Name, mat.Asset });

        // Triangles -> faces.
        struct Tri
        {
            uint32_t Corner[3]; // render vertex indices
            int32_t Material;
        };
        std::vector<Tri> tris;
        auto addRange = [&](uint32_t offset, uint32_t count, int32_t material) {
            for (size_t i = offset; i + 3 <= (size_t)offset + count && i + 3 <= data.Indices.size(); i += 3)
            {
                Tri t{ { data.Indices[i], data.Indices[i + 1], data.Indices[i + 2] }, material };
                uint32_t a = remap[t.Corner[0]], b = remap[t.Corner[1]], c = remap[t.Corner[2]];
                if (a == b || b == c || a == c) continue; // degenerate after welding
                tris.push_back(t);
            }
        };
        if (data.SubMeshes.empty()) addRange(0, (uint32_t)data.Indices.size(), 0);
        else
            for (const auto& sm : data.SubMeshes) addRange(sm.IndexOffset, sm.IndexCount, std::max(0, sm.MaterialSlot));

        std::vector<int32_t> joined(tris.size(), -1);
        auto triNormal = [&](const Tri& t) {
            glm::vec3 a = m.Positions[remap[t.Corner[0]]], b = m.Positions[remap[t.Corner[1]]], c = m.Positions[remap[t.Corner[2]]];
            glm::vec3 n = glm::cross(b - a, c - a);
            float len = glm::length(n);
            return len > 1e-20f ? n / len : glm::vec3(0.0f);
        };
        auto isSmooth = [&](const Tri& t) {
            glm::vec3 n = triNormal(t);
            for (uint32_t c : t.Corner)
                if (glm::dot(glm::normalize(data.Vertices[c].Normal + glm::vec3(1e-30f)), n) < 0.9995f) return true;
            return false;
        };
        std::vector<Face> quads; // joined pairs
        std::vector<std::vector<glm::vec3>> quadNormals, faceNormals; // the file's normals per corner
        if (joinQuads)
        {
            // Candidate pairs across shared edges: coplanar, same material and shading, matching UVs along the edge,
            // convex. Best (most square) first.
            std::unordered_map<EdgeKey, std::vector<uint32_t>> edgeTris;
            for (uint32_t i = 0; i < tris.size(); ++i)
                for (int k = 0; k < 3; ++k) edgeTris[MakeEdgeKey(remap[tris[i].Corner[k]], remap[tris[i].Corner[(k + 1) % 3]])].push_back(i);
            struct Pair
            {
                uint32_t A, B;
                float Score;
            };
            std::vector<Pair> pairs;
            for (auto& [key, list] : edgeTris)
            {
                if (list.size() != 2) continue;
                const Tri &ta = tris[list[0]], &tb = tris[list[1]];
                if (ta.Material != tb.Material) continue;
                glm::vec3 na = triNormal(ta), nb = triNormal(tb);
                if (glm::dot(na, nb) < 0.9998f) continue;
                if (isSmooth(ta) != isSmooth(tb)) continue;
                // UVs must agree at the shared vertices.
                bool uvOk = true;
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j)
                        if (remap[ta.Corner[i]] == remap[tb.Corner[j]] && glm::distance(data.Vertices[ta.Corner[i]].UV, data.Vertices[tb.Corner[j]].UV) > 1e-5f) uvOk = false;
                if (!uvOk) continue;
                // Squareness: the shared edge should be the long diagonal.
                float diag = glm::distance(m.Positions[EdgeA(key)], m.Positions[EdgeB(key)]);
                float longest = 0.0f;
                for (const Tri* t : { &ta, &tb })
                    for (int k = 0; k < 3; ++k)
                        longest = std::max(longest, glm::distance(m.Positions[remap[t->Corner[k]]], m.Positions[remap[t->Corner[(k + 1) % 3]]]));
                pairs.push_back({ list[0], list[1], diag / std::max(longest, 1e-12f) });
            }
            std::sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) { return a.Score > b.Score; });
            for (const Pair& p : pairs)
            {
                if (joined[p.A] >= 0 || joined[p.B] >= 0) continue;
                const Tri &ta = tris[p.A], &tb = tris[p.B];
                // ta rotated so its shared edge comes first (x -> y), tb's third vertex w: the quad is x, w, y, z.
                int sa = -1, wb = -1;
                for (int k = 0; k < 3 && sa < 0; ++k)
                {
                    uint32_t x = remap[ta.Corner[k]], y = remap[ta.Corner[(k + 1) % 3]];
                    for (int j = 0; j < 3; ++j)
                        if (remap[tb.Corner[j]] == y && remap[tb.Corner[(j + 1) % 3]] == x)
                        {
                            sa = k;
                            wb = (j + 2) % 3;
                        }
                }
                if (sa < 0) continue; // opposite windings: not joined
                uint32_t cx = ta.Corner[sa], cy = ta.Corner[(sa + 1) % 3], cz = ta.Corner[(sa + 2) % 3], cw = tb.Corner[wb];
                // Convex in its plane?
                glm::vec3 n = triNormal(ta);
                glm::vec3 q[4] = { m.Positions[remap[cx]], m.Positions[remap[cw]], m.Positions[remap[cy]], m.Positions[remap[cz]] };
                bool convex = true;
                for (int k = 0; k < 4; ++k)
                    if (glm::dot(glm::cross(q[(k + 1) % 4] - q[k], q[(k + 2) % 4] - q[(k + 1) % 4]), n) <= 1e-12f) convex = false;
                if (!convex) continue;
                Face f;
                quadNormals.emplace_back();
                for (uint32_t c : { cx, cw, cy, cz })
                {
                    f.Verts.push_back(remap[c]);
                    f.UVs.push_back(data.Vertices[c].UV);
                    f.Colors.push_back(data.Vertices[c].Color);
                    quadNormals.back().push_back(data.Vertices[c].Normal);
                }
                f.Material = ta.Material;
                f.Smooth = isSmooth(ta);
                joined[p.A] = joined[p.B] = (int32_t)quads.size();
                quads.push_back(std::move(f));
            }
        }
        // Faces in the order of their first triangle.
        std::vector<uint8_t> emitted(quads.size(), 0);
        for (uint32_t i = 0; i < tris.size(); ++i)
        {
            if (joined[i] >= 0)
            {
                if (!emitted[joined[i]])
                {
                    m.Faces.push_back(quads[joined[i]]);
                    faceNormals.push_back(quadNormals[joined[i]]);
                }
                emitted[joined[i]] = 1;
                continue;
            }
            Face f;
            faceNormals.emplace_back();
            for (uint32_t c : tris[i].Corner)
            {
                f.Verts.push_back(remap[c]);
                f.UVs.push_back(data.Vertices[c].UV);
                f.Colors.push_back(data.Vertices[c].Color);
                faceNormals.back().push_back(data.Vertices[c].Normal);
            }
            f.Material = tris[i].Material;
            f.Smooth = isSmooth(tris[i]);
            m.Faces.push_back(std::move(f));
        }
        m.Changed();
        // Smooth surfaces with hard edges (the file's normals split along an edge between smooth faces) keep them as
        // sharp edges.
        const Topology& topo = m.Topo();
        auto cornerNormal = [&](uint32_t f, uint32_t v) {
            const auto& verts = m.Faces[f].Verts;
            for (size_t c = 0; c < verts.size(); ++c)
                if (verts[c] == v) return faceNormals[f][c];
            return glm::vec3(0.0f);
        };
        for (size_t e = 0; e < topo.Edges.size(); ++e)
        {
            const auto& ef = topo.EdgeFaces[e];
            if (ef.size() != 2 || !m.Faces[ef[0]].Smooth || !m.Faces[ef[1]].Smooth) continue;
            for (uint32_t v : { EdgeA(topo.Edges[e]), EdgeB(topo.Edges[e]) })
            {
                glm::vec3 a = cornerNormal(ef[0], v), b = cornerNormal(ef[1], v);
                if (glm::dot(a, b) < 0.999f * glm::length(a) * glm::length(b))
                {
                    m.EdgeAttrs[topo.Edges[e]].Sharp = true;
                    break;
                }
            }
        }
        return m;
    }

    // ---- .dmodel files

    namespace
    {
        double Round(float f) { return std::round((double)f * 1e6) / 1e6; }
    }

    json EditableMesh::ToJson() const
    {
        if (EditedShape >= 0) return Canonical().ToJson();
        json j;
        j["format"] = "dmodel";
        j["version"] = 1;
        j["name"] = Name;
        json pos = json::array();
        for (const auto& p : Positions)
        {
            pos.push_back(Round(p.x));
            pos.push_back(Round(p.y));
            pos.push_back(Round(p.z));
        }
        j["positions"] = std::move(pos);
        json sizes = json::array(), verts = json::array(), uvs = json::array(), mats = json::array(), smooth = json::array(),
             sets = json::array();
        bool anyMaterial = false, anySet = false;
        for (uint32_t f = 0; f < Faces.size(); ++f)
        {
            const Face& face = Faces[f];
            sizes.push_back(face.Verts.size());
            for (size_t c = 0; c < face.Verts.size(); ++c)
            {
                verts.push_back(face.Verts[c]);
                glm::vec2 uv = c < face.UVs.size() ? face.UVs[c] : glm::vec2(0.0f);
                uvs.push_back(Round(uv.x));
                uvs.push_back(Round(uv.y));
            }
            mats.push_back(face.Material);
            anyMaterial |= face.Material != 0;
            sets.push_back(face.FaceSet);
            anySet |= face.FaceSet != 0;
            if (face.Smooth) smooth.push_back(f);
        }
        j["faceSizes"] = std::move(sizes);
        j["faceVerts"] = std::move(verts);
        j["uvs"] = std::move(uvs);
        if (anyMaterial) j["faceMaterials"] = std::move(mats);
        if (anySet) j["faceSets"] = std::move(sets);
        if (!smooth.empty()) j["smoothFaces"] = std::move(smooth);
        if (!LooseEdges.empty())
        {
            json loose = json::array();
            for (EdgeKey k : LooseEdges)
            {
                loose.push_back(EdgeA(k));
                loose.push_back(EdgeB(k));
            }
            j["looseEdges"] = std::move(loose);
        }
        // Edge attributes: [a, b, sharp | seam << 1, crease].
        json edges = json::array();
        std::vector<std::pair<EdgeKey, EdgeData>> sorted(EdgeAttrs.begin(), EdgeAttrs.end());
        std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.first < b.first; });
        for (auto& [k, d] : sorted)
            if (d.Sharp || d.Seam || d.Crease != 0.0f) edges.push_back({ EdgeA(k), EdgeB(k), (d.Sharp ? 1 : 0) | (d.Seam ? 2 : 0), Round(d.Crease) });
        if (!edges.empty()) j["edges"] = std::move(edges);
        // Slots: a name, or [name, material GUID] when the slot has a material.
        if (!MaterialSlots.empty())
        {
            json slots = json::array();
            for (const auto& slot : MaterialSlots)
                slots.push_back(slot.Material ? json::array({ slot.Name, slot.Material }) : json(slot.Name));
            j["materials"] = std::move(slots);
        }
        if (AutoSmooth) j["autoSmooth"] = Round(AutoSmoothAngle);
        if (!Modifiers.empty())
        {
            json mods = json::array();
            for (const Modifier& m : Modifiers) mods.push_back(m.ToJson());
            j["modifiers"] = std::move(mods);
        }
        // Selection and hiding (kept like Blender keeps them in the file).
        auto flagged = [&](uint8_t flag) {
            json s = json::object();
            json v = json::array(), f = json::array(), e = json::array();
            for (uint32_t i = 0; i < VertFlags.size(); ++i)
                if (VertFlags[i] & flag) v.push_back(i);
            for (uint32_t i = 0; i < Faces.size(); ++i)
                if (Faces[i].Flags & flag) f.push_back(i);
            for (auto& [k, d] : sorted)
                if (d.Flags & flag)
                {
                    e.push_back(EdgeA(k));
                    e.push_back(EdgeB(k));
                }
            if (!v.empty()) s["verts"] = std::move(v);
            if (!e.empty()) s["edges"] = std::move(e);
            if (!f.empty()) s["faces"] = std::move(f);
            return s;
        };
        // UV Editor selection and pins: corners numbered across all faces.
        json uvSel = json::array(), uvPin = json::array();
        size_t cornerIndex = 0;
        for (const Face& face : Faces)
            for (size_t c = 0; c < face.Verts.size(); ++c, ++cornerIndex)
            {
                uint8_t bits = face.CornerFlags(c);
                if (bits & UVSelected) uvSel.push_back(cornerIndex);
                if (bits & UVPinned) uvPin.push_back(cornerIndex);
            }
        // Vertex colors: one per corner (in face order) when any isn't white.
        if (HasColors())
        {
            json colors = json::array();
            for (const Face& face : Faces)
                for (size_t c = 0; c < face.Verts.size(); ++c) colors.push_back(face.ColorAt(c));
            j["colors"] = std::move(colors);
        }
        // The armature, weights ([vertex, count, bone, weight, ...]), shape keys and actions.
        auto vec3 = [](const glm::vec3& v) { return json::array({ Round(v.x), Round(v.y), Round(v.z) }); };
        if (!Bones.empty())
        {
            json bones = json::array();
            for (const Bone& b : Bones)
            {
                json o = { { "name", b.Name }, { "parent", b.Parent }, { "head", vec3(b.Head) }, { "tail", vec3(b.Tail) } };
                if (b.Roll != 0.0f) o["roll"] = Round(b.Roll);
                if (!b.Deform) o["deform"] = false;
                if (std::abs(b.PoseRotation.w) < 0.999999f) o["poseRotation"] = { b.PoseRotation.x, b.PoseRotation.y, b.PoseRotation.z, b.PoseRotation.w };
                if (b.PoseLocation != glm::vec3(0.0f)) o["poseLocation"] = vec3(b.PoseLocation);
                if (b.PoseScale != glm::vec3(1.0f)) o["poseScale"] = vec3(b.PoseScale);
                if (b.IKTarget >= 0)
                {
                    o["ikTarget"] = b.IKTarget;
                    o["ikChain"] = b.IKChain;
                }
                if (b.Segments > 1)
                {
                    o["segments"] = b.Segments;
                    o["easeIn"] = Round(b.EaseIn);
                    o["easeOut"] = Round(b.EaseOut);
                }
                o["envelope"] = { Round(b.HeadRadius), Round(b.TailRadius), Round(b.EnvelopeDistance), Round(b.EnvelopeWeight) };
                bones.push_back(std::move(o));
            }
            j["bones"] = std::move(bones);
        }
        if (Weights.size() == Positions.size())
        {
            json weights = json::array();
            for (uint32_t v = 0; v < Weights.size(); ++v)
            {
                if (Weights[v].empty()) continue;
                weights.push_back(v);
                weights.push_back(Weights[v].size());
                for (const VertexWeight& w : Weights[v])
                {
                    weights.push_back(w.Bone);
                    weights.push_back(Round(w.Weight));
                }
            }
            if (!weights.empty()) j["weights"] = std::move(weights);
        }
        if (!ShapeKeys.empty())
        {
            json keys = json::array();
            for (const ShapeKey& k : ShapeKeys)
            {
                json shapePos = json::array();
                for (const auto& p : k.Positions)
                {
                    shapePos.push_back(Round(p.x));
                    shapePos.push_back(Round(p.y));
                    shapePos.push_back(Round(p.z));
                }
                keys.push_back({ { "name", k.Name }, { "value", Round(k.Value) }, { "positions", std::move(shapePos) } });
            }
            j["shapeKeys"] = std::move(keys);
        }
        if (!Actions.empty())
        {
            json actions = json::array();
            for (const Action& a : Actions)
            {
                json keys = json::array();
                for (const ActionKey& k : a.Keys)
                {
                    json rot = json::array(), loc = json::array(), scl = json::array();
                    for (size_t b = 0; b < k.Rotations.size(); ++b)
                    {
                        for (float x : { k.Rotations[b].x, k.Rotations[b].y, k.Rotations[b].z, k.Rotations[b].w }) rot.push_back(Round(x));
                        for (int c = 0; c < 3; ++c) loc.push_back(Round(k.Locations[b][c]));
                        for (int c = 0; c < 3; ++c) scl.push_back(Round(k.Scales[b][c]));
                    }
                    json key = { { "time", Round(k.Time) }, { "rotations", std::move(rot) }, { "locations", std::move(loc) }, { "scales", std::move(scl) } };
                    if (!k.Keyed.empty())
                    {
                        json keyed = json::array();
                        for (size_t b = 0; b < k.Keyed.size(); ++b)
                            if (k.Keyed[b]) keyed.push_back(b);
                        key["bones"] = std::move(keyed);
                    }
                    if (!k.Shapes.empty())
                    {
                        json shapes = json::array();
                        for (float v : k.Shapes) shapes.push_back(Round(v));
                        key["shapes"] = std::move(shapes);
                    }
                    // Graph Editor curves: [bone, interpolation, free bits, 9 slopes in, 9 slopes out] for the bones
                    // with any.
                    json curves = json::array();
                    for (size_t b = 0; b < k.Curves.size() && b < k.Rotations.size(); ++b)
                    {
                        const KeyCurve& c = k.Curves[b];
                        if (c.IsDefault()) continue;
                        json e = json::array({ b, (int)c.Interp, c.Free });
                        for (float s : c.SlopeIn) e.push_back(Round(s));
                        for (float s : c.SlopeOut) e.push_back(Round(s));
                        curves.push_back(std::move(e));
                    }
                    if (!curves.empty()) key["curves"] = std::move(curves);
                    // Shape keys' curves: [shape, interpolation, free, slope in, slope out].
                    json shapeCurves = json::array();
                    for (size_t s = 0; s < k.ShapeCurves.size() && s < k.Shapes.size(); ++s)
                    {
                        const KeyCurve& c = k.ShapeCurves[s];
                        if (!c.IsDefault()) shapeCurves.push_back({ s, (int)c.Interp, c.Free & 1, Round(c.SlopeIn[0]), Round(c.SlopeOut[0]) });
                    }
                    if (!shapeCurves.empty()) key["shapeCurves"] = std::move(shapeCurves);
                    keys.push_back(std::move(key));
                }
                actions.push_back({ { "name", a.Name }, { "keys", std::move(keys) } });
            }
            j["actions"] = std::move(actions);
        }
        // Curves and text.
        if (!Curves.empty())
        {
            json curves = json::array();
            for (const Curve& c : Curves)
            {
                json pts = json::array();
                for (const CurvePoint& p : c.Points)
                {
                    json pt = { Round(p.Position.x), Round(p.Position.y), Round(p.Position.z), Round(p.Radius), Round(p.Tilt), p.Sharp ? 1 : 0, (int)p.Flags };
                    if (p.HandleType != 0)
                        for (float v : { (float)p.HandleType, p.HandleIn.x, p.HandleIn.y, p.HandleIn.z, p.HandleOut.x, p.HandleOut.y, p.HandleOut.z }) pt.push_back(Round(v));
                    pts.push_back(std::move(pt));
                }
                curves.push_back({ { "cyclic", c.Cyclic }, { "points", std::move(pts) } });
            }
            j["curves"] = std::move(curves);
            const CurveSettings& s = CurveOptions;
            j["curveSettings"] = { { "resolution", s.Resolution }, { "bevelDepth", Round(s.BevelDepth) }, { "bevelResolution", s.BevelResolution },
                                   { "extrude", Round(s.Extrude) }, { "fill", s.Fill }, { "caps", s.Caps }, { "smooth", s.Smooth } };
        }
        if (Text.Enabled)
            j["text"] = { { "body", Text.Body }, { "font", Text.Font }, { "size", Round(Text.Size) }, { "depth", Round(Text.Depth) }, { "bevel", Round(Text.Bevel) }, { "spacing", Round(Text.Spacing) },
                          { "lineSpacing", Round(Text.LineSpacing) }, { "align", Text.Align }, { "resolution", Text.Resolution } };
        // Sculpt mask: [vertex, value] pairs of the masked vertices.
        if (Mask.size() == Positions.size())
        {
            json mask = json::array();
            for (uint32_t v = 0; v < Mask.size(); ++v)
                if (Mask[v] > 0.0f)
                {
                    mask.push_back(v);
                    mask.push_back(Round(Mask[v]));
                }
            if (!mask.empty()) j["mask"] = std::move(mask);
        }
        if (!uvSel.empty()) j["uvSelected"] = std::move(uvSel);
        if (!uvPin.empty()) j["uvPinned"] = std::move(uvPin);
        if (json s = flagged(Selected); !s.empty()) j["selected"] = std::move(s);
        if (json h = flagged(Hidden); !h.empty()) j["hidden"] = std::move(h);
        return j;
    }

    bool EditableMesh::FromJson(const json& j, EditableMesh& out)
    {
        out = EditableMesh();
        if (!j.is_object() || j.value("format", "") != "dmodel") return false;
        out.Name = j.value("name", "");
        const json& pos = j.value("positions", json::array());
        if (!pos.is_array() || pos.size() % 3) return false;
        for (size_t i = 0; i + 2 < pos.size(); i += 3) out.AddVertex({ pos[i].get<float>(), pos[i + 1].get<float>(), pos[i + 2].get<float>() });
        uint32_t vc = out.VertexCount();
        const json sizes = j.value("faceSizes", json::array()), verts = j.value("faceVerts", json::array()), uvs = j.value("uvs", json::array());
        const json mats = j.value("faceMaterials", json::array()), faceSets = j.value("faceSets", json::array());
        size_t corner = 0;
        std::set<size_t> skipped;
        for (size_t f = 0; f < sizes.size(); ++f)
        {
            size_t n = sizes[f].get<size_t>();
            if (corner + n > verts.size()) return false;
            Face face;
            bool valid = n >= 3;
            for (size_t c = 0; c < n; ++c, ++corner)
            {
                uint32_t v = verts[corner].get<uint32_t>();
                valid &= v < vc;
                face.Verts.push_back(v);
                glm::vec2 uv(0.0f);
                if (2 * corner + 1 < uvs.size()) uv = { uvs[2 * corner].get<float>(), uvs[2 * corner + 1].get<float>() };
                face.UVs.push_back(uv);
            }
            face.Material = f < mats.size() ? mats[f].get<int32_t>() : 0;
            face.FaceSet = f < faceSets.size() ? faceSets[f].get<int32_t>() : 0;
            if (valid) out.Faces.push_back(std::move(face));
            else skipped.insert(f);
            if (!valid) Log::Warn("Model '{}': face {} skipped (bad vertex indices)", out.Name, f);
        }
        for (const auto& s : j.value("smoothFaces", json::array()))
            if (s.get<size_t>() < out.Faces.size()) out.Faces[s.get<size_t>()].Smooth = true;
        const json loose = j.value("looseEdges", json::array());
        for (size_t i = 0; i + 1 < loose.size(); i += 2)
        {
            uint32_t a = loose[i].get<uint32_t>(), b = loose[i + 1].get<uint32_t>();
            if (a < vc && b < vc && a != b) out.LooseEdges.push_back(MakeEdgeKey(a, b));
        }
        for (const auto& e : j.value("edges", json::array()))
        {
            if (!e.is_array() || e.size() < 4) continue;
            uint32_t a = e[0].get<uint32_t>(), b = e[1].get<uint32_t>();
            if (a >= vc || b >= vc) continue;
            EdgeData& d = out.EdgeAttrs[MakeEdgeKey(a, b)];
            int bits = e[2].get<int>();
            d.Sharp = bits & 1;
            d.Seam = bits & 2;
            d.Crease = e[3].get<float>();
        }
        for (const auto& m : j.value("materials", json::array()))
        {
            if (m.is_string()) out.MaterialSlots.push_back({ m.get<std::string>(), 0 });
            else if (m.is_array() && m.size() == 2 && m[0].is_string() && m[1].is_number_unsigned())
                out.MaterialSlots.push_back({ m[0].get<std::string>(), m[1].get<uint64_t>() });
        }
        if (j.contains("autoSmooth"))
        {
            out.AutoSmooth = true;
            out.AutoSmoothAngle = j["autoSmooth"].get<float>();
        }
        for (const auto& m : j.value("modifiers", json::array()))
        {
            Modifier mod;
            if (Modifier::FromJson(m, mod)) out.Modifiers.push_back(mod);
        }
        auto readFlags = [&](const char* key, uint8_t flag) {
            if (!j.contains(key)) return;
            const json& s = j[key];
            for (const auto& v : s.value("verts", json::array()))
                if (v.get<uint32_t>() < vc) out.VertFlags[v.get<uint32_t>()] |= flag;
            for (const auto& f : s.value("faces", json::array()))
                if (f.get<size_t>() < out.Faces.size()) out.Faces[f.get<size_t>()].Flags |= flag;
            const json e = s.value("edges", json::array());
            for (size_t i = 0; i + 1 < e.size(); i += 2)
            {
                uint32_t a = e[i].get<uint32_t>(), b = e[i + 1].get<uint32_t>();
                if (a < vc && b < vc) out.EdgeAttrs[MakeEdgeKey(a, b)].Flags |= flag;
            }
        };
        // Corner numbers to faces (only the faces kept: a skipped face's corners count but are dropped).
        auto readCorners = [&](const char* key, uint8_t flag) {
            if (!j.contains(key)) return;
            std::vector<size_t> list;
            for (const auto& c : j[key]) list.push_back(c.get<size_t>());
            std::sort(list.begin(), list.end());
            size_t k = 0, first = 0, fi = 0;
            for (size_t f = 0; f < sizes.size() && k < list.size(); ++f)
            {
                size_t n = sizes[f].get<size_t>();
                bool kept = fi < out.Faces.size() && skipped.count(f) == 0;
                for (; k < list.size() && list[k] < first + n; ++k)
                    if (kept && list[k] >= first) out.Faces[fi].SetCornerFlag(list[k] - first, flag, true);
                if (kept) ++fi;
                first += n;
            }
        };
        auto readVec3 = [](const json& a, glm::vec3 fallback) {
            if (!a.is_array() || a.size() < 3) return fallback;
            return glm::vec3(a[0].get<float>(), a[1].get<float>(), a[2].get<float>());
        };
        for (const auto& o : j.value("bones", json::array()))
        {
            Bone b;
            b.Name = o.value("name", "Bone");
            b.Parent = o.value("parent", -1);
            b.Head = readVec3(o.value("head", json()), glm::vec3(0.0f));
            b.Tail = readVec3(o.value("tail", json()), glm::vec3(0, 0.2f, 0));
            b.Roll = o.value("roll", 0.0f);
            b.Deform = o.value("deform", true);
            if (o.contains("poseRotation") && o["poseRotation"].size() == 4)
            {
                const json& r = o["poseRotation"];
                b.PoseRotation = glm::normalize(glm::quat(r[3].get<float>(), r[0].get<float>(), r[1].get<float>(), r[2].get<float>()));
            }
            b.PoseLocation = readVec3(o.value("poseLocation", json()), glm::vec3(0.0f));
            b.PoseScale = readVec3(o.value("poseScale", json()), glm::vec3(1.0f));
            b.IKTarget = o.value("ikTarget", -1);
            b.IKChain = std::clamp(o.value("ikChain", 2), 1, 64);
            b.Segments = std::clamp(o.value("segments", 1), 1, 32);
            b.EaseIn = o.value("easeIn", 1.0f);
            b.EaseOut = o.value("easeOut", 1.0f);
            if (const json env = o.value("envelope", json()); env.is_array() && env.size() >= 4)
            {
                b.HeadRadius = env[0].get<float>();
                b.TailRadius = env[1].get<float>();
                b.EnvelopeDistance = env[2].get<float>();
                b.EnvelopeWeight = env[3].get<float>();
            }
            out.Bones.push_back(b);
        }
        for (Bone& b : out.Bones)
            if (b.Parent >= (int)out.Bones.size() || Rig::WouldLoop(out, (int)(&b - &out.Bones[0]), b.Parent)) b.Parent = -1;
        if (j.contains("weights"))
        {
            const json& w = j["weights"];
            out.Weights.assign(vc, {});
            size_t i = 0;
            while (i + 1 < w.size())
            {
                uint32_t v = w[i].get<uint32_t>();
                size_t count = w[i + 1].get<size_t>();
                i += 2;
                for (size_t k = 0; k < count && i + 1 < w.size(); ++k, i += 2)
                {
                    uint32_t bone = w[i].get<uint32_t>();
                    if (v < vc && bone < out.Bones.size()) out.Weights[v].push_back({ (uint16_t)bone, w[i + 1].get<float>() });
                }
            }
        }
        for (const auto& o : j.value("shapeKeys", json::array()))
        {
            ShapeKey k;
            k.Name = o.value("name", "Key");
            k.Value = o.value("value", 0.0f);
            const json shapePos = o.value("positions", json::array());
            for (size_t i = 0; i + 2 < shapePos.size(); i += 3)
                k.Positions.push_back({ shapePos[i].get<float>(), shapePos[i + 1].get<float>(), shapePos[i + 2].get<float>() });
            if (k.Positions.size() == vc) out.ShapeKeys.push_back(std::move(k));
            else Log::Warn("Model '{}': shape key '{}' skipped (its vertex count differs)", out.Name, k.Name);
        }
        for (const auto& o : j.value("actions", json::array()))
        {
            Action a;
            a.Name = o.value("name", "Action");
            for (const auto& kj : o.value("keys", json::array()))
            {
                ActionKey k;
                k.Time = kj.value("time", 0.0f);
                const json rot = kj.value("rotations", json::array()), loc = kj.value("locations", json::array()), scl = kj.value("scales", json::array());
                for (size_t b = 0; 4 * b + 3 < rot.size() && 3 * b + 2 < loc.size() && 3 * b + 2 < scl.size(); ++b)
                {
                    k.Rotations.push_back(glm::normalize(glm::quat(rot[4 * b + 3].get<float>(), rot[4 * b].get<float>(), rot[4 * b + 1].get<float>(), rot[4 * b + 2].get<float>())));
                    k.Locations.push_back({ loc[3 * b].get<float>(), loc[3 * b + 1].get<float>(), loc[3 * b + 2].get<float>() });
                    k.Scales.push_back({ scl[3 * b].get<float>(), scl[3 * b + 1].get<float>(), scl[3 * b + 2].get<float>() });
                }
                if (kj.contains("bones"))
                {
                    k.Keyed.assign(k.Rotations.size(), 0);
                    for (const auto& b : kj["bones"])
                        if (b.get<size_t>() < k.Keyed.size()) k.Keyed[b.get<size_t>()] = 1;
                }
                for (const auto& v : kj.value("shapes", json::array())) k.Shapes.push_back(v.get<float>());
                for (const auto& e : kj.value("curves", json::array()))
                {
                    if (!e.is_array() || e.size() < 3 + 2 * kBoneChannels) continue;
                    size_t b = e[0].get<size_t>();
                    if (b >= k.Rotations.size()) continue;
                    KeyCurve& c = k.EditCurve(b);
                    c.Interp = (KeyInterp)std::clamp(e[1].get<int>(), 0, 2);
                    c.Free = (uint16_t)e[2].get<int>();
                    for (int i = 0; i < kBoneChannels; ++i)
                    {
                        c.SlopeIn[(size_t)i] = e[3 + (size_t)i].get<float>();
                        c.SlopeOut[(size_t)i] = e[3 + kBoneChannels + (size_t)i].get<float>();
                    }
                }
                for (const auto& e : kj.value("shapeCurves", json::array()))
                {
                    if (!e.is_array() || e.size() < 5) continue;
                    size_t s = e[0].get<size_t>();
                    if (s >= k.Shapes.size()) continue;
                    KeyCurve& c = k.EditShapeCurve(s);
                    c.Interp = (KeyInterp)std::clamp(e[1].get<int>(), 0, 2);
                    c.Free = (uint16_t)(e[2].get<int>() & 1);
                    c.SlopeIn[0] = e[3].get<float>();
                    c.SlopeOut[0] = e[4].get<float>();
                }
                a.Keys.push_back(std::move(k));
            }
            std::sort(a.Keys.begin(), a.Keys.end(), [](const ActionKey& x, const ActionKey& y) { return x.Time < y.Time; });
            out.Actions.push_back(std::move(a));
        }
        for (const auto& cj : j.value("curves", json::array()))
        {
            Curve c;
            c.Cyclic = cj.value("cyclic", false);
            for (const auto& p : cj.value("points", json::array()))
            {
                if (!p.is_array() || p.size() < 3) continue;
                CurvePoint cp;
                cp.Position = { p[0].get<float>(), p[1].get<float>(), p[2].get<float>() };
                if (p.size() > 3) cp.Radius = p[3].get<float>();
                if (p.size() > 4) cp.Tilt = p[4].get<float>();
                if (p.size() > 5) cp.Sharp = p[5].get<int>() != 0;
                if (p.size() > 6) cp.Flags = (uint8_t)p[6].get<int>();
                if (p.size() > 13)
                {
                    cp.HandleType = (uint8_t)std::clamp((int)p[7].get<float>(), 0, 2);
                    cp.HandleIn = { p[8].get<float>(), p[9].get<float>(), p[10].get<float>() };
                    cp.HandleOut = { p[11].get<float>(), p[12].get<float>(), p[13].get<float>() };
                }
                c.Points.push_back(cp);
            }
            out.Curves.push_back(std::move(c));
        }
        if (j.contains("curveSettings"))
        {
            const json& s = j["curveSettings"];
            CurveSettings& o = out.CurveOptions;
            o.Resolution = std::clamp(s.value("resolution", o.Resolution), 1, 64);
            o.BevelDepth = s.value("bevelDepth", o.BevelDepth);
            o.BevelResolution = std::clamp(s.value("bevelResolution", o.BevelResolution), 3, 64);
            o.Extrude = s.value("extrude", o.Extrude);
            o.Fill = s.value("fill", o.Fill);
            o.Caps = s.value("caps", o.Caps);
            o.Smooth = s.value("smooth", o.Smooth);
        }
        if (j.contains("text"))
        {
            const json& t = j["text"];
            TextSettings& o = out.Text;
            o.Enabled = true;
            o.Body = t.value("body", "");
            o.Font = t.value("font", (uint64_t)0);
            o.Size = t.value("size", o.Size);
            o.Depth = t.value("depth", o.Depth);
            o.Bevel = t.value("bevel", o.Bevel);
            o.Spacing = t.value("spacing", o.Spacing);
            o.LineSpacing = t.value("lineSpacing", o.LineSpacing);
            o.Align = std::clamp(t.value("align", o.Align), 0, 2);
            o.Resolution = std::clamp(t.value("resolution", o.Resolution), 1, 32);
        }
        if (j.contains("colors"))
        {
            // (corners of skipped faces count too)
            const json& colors = j["colors"];
            size_t at = 0, fi = 0;
            for (size_t f = 0; f < sizes.size(); ++f)
            {
                size_t n = sizes[f].get<size_t>();
                if (!skipped.count(f) && fi < out.Faces.size())
                {
                    Face& face = out.Faces[fi++];
                    for (size_t c = 0; c < n && at + c < colors.size(); ++c) face.SetColor(c, colors[at + c].get<uint32_t>());
                }
                at += n;
            }
        }
        if (j.contains("mask"))
        {
            const json& mask = j["mask"];
            out.Mask.assign(vc, 0.0f);
            for (size_t i = 0; i + 1 < mask.size(); i += 2)
                if (mask[i].get<uint32_t>() < vc) out.Mask[mask[i].get<uint32_t>()] = std::clamp(mask[i + 1].get<float>(), 0.0f, 1.0f);
        }
        readCorners("uvSelected", UVSelected);
        readCorners("uvPinned", UVPinned);
        readFlags("selected", Selected);
        readFlags("hidden", Hidden);
        out.Changed();
        out.PruneEdgeAttrs();
        return true;
    }

    bool EditableMesh::Save(const fs::path& path) const
    {
        std::ofstream file(path, std::ios::binary);
        if (!file) return false;
        file << ToJson().dump();
        return (bool)file;
    }

    bool EditableMesh::Load(const fs::path& path, EditableMesh& out)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file) return false;
        json j = json::parse(file, nullptr, false);
        if (j.is_discarded() || !FromJson(j, out))
        {
            Log::Error("'{}' is not a valid model file", path.filename().string());
            return false;
        }
        if (out.Name.empty()) out.Name = path.stem().string();
        return true;
    }
}
