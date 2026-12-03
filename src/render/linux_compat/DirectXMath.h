#pragma once

// Portable DirectXMath subset for non-Windows builds (row-major 4x4 matrices,
// row-vector multiplication v * M, matching DirectXMath conventions).

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

namespace DirectX
{

struct alignas(16) XMVECTOR
{
    float v[4];
};

using FXMVECTOR = XMVECTOR;
using CXMVECTOR = const XMVECTOR&;

inline constexpr XMVECTOR g_XMZero = {{0.0f, 0.0f, 0.0f, 0.0f}};

struct alignas(16) XMMATRIX
{
    XMVECTOR r[4];
};

using FXMMATRIX = const XMMATRIX&;
using CXMMATRIX = const XMMATRIX&;

struct XMFLOAT4X4
{
    union
    {
        struct
        {
            float _11, _12, _13, _14;
            float _21, _22, _23, _24;
            float _31, _32, _33, _34;
            float _41, _42, _43, _44;
        };
        float m[4][4];
    };

    XMFLOAT4X4() = default;
    explicit XMFLOAT4X4(const float* p)
    {
        std::memcpy(&m[0][0], p, 16 * sizeof(float));
    }
};

inline XMVECTOR XMVectorSet(float x, float y, float z, float w)
{
    return XMVECTOR{{x, y, z, w}};
}

inline float XMVectorGetX(FXMVECTOR v) { return v.v[0]; }
inline float XMVectorGetY(FXMVECTOR v) { return v.v[1]; }
inline float XMVectorGetZ(FXMVECTOR v) { return v.v[2]; }
inline float XMVectorGetW(FXMVECTOR v) { return v.v[3]; }

inline XMVECTOR XMVectorNegate(FXMVECTOR v)
{
    return XMVECTOR{{-v.v[0], -v.v[1], -v.v[2], -v.v[3]}};
}

inline XMVECTOR XMVectorAdd(FXMVECTOR a, FXMVECTOR b)
{
    return XMVECTOR{{a.v[0] + b.v[0], a.v[1] + b.v[1], a.v[2] + b.v[2], a.v[3] + b.v[3]}};
}

inline XMVECTOR XMVectorSubtract(FXMVECTOR a, FXMVECTOR b)
{
    return XMVECTOR{{a.v[0] - b.v[0], a.v[1] - b.v[1], a.v[2] - b.v[2], a.v[3] - b.v[3]}};
}

inline XMVECTOR XMVectorScale(FXMVECTOR v, float s)
{
    return XMVECTOR{{v.v[0] * s, v.v[1] * s, v.v[2] * s, v.v[3] * s}};
}

inline XMVECTOR XMVectorLerp(FXMVECTOR a, FXMVECTOR b, float t)
{
    return XMVECTOR{{
        a.v[0] + (b.v[0] - a.v[0]) * t,
        a.v[1] + (b.v[1] - a.v[1]) * t,
        a.v[2] + (b.v[2] - a.v[2]) * t,
        a.v[3] + (b.v[3] - a.v[3]) * t,
    }};
}

inline XMVECTOR XMVector3LengthSq(FXMVECTOR v)
{
    const float d = v.v[0] * v.v[0] + v.v[1] * v.v[1] + v.v[2] * v.v[2];
    return XMVECTOR{{d, d, d, d}};
}

inline XMVECTOR XMVector3Length(FXMVECTOR v)
{
    const float l = std::sqrt(v.v[0] * v.v[0] + v.v[1] * v.v[1] + v.v[2] * v.v[2]);
    return XMVECTOR{{l, l, l, l}};
}

inline XMVECTOR XMVector4Transform(FXMVECTOR v, FXMMATRIX m)
{
    XMVECTOR out{};
    for (int c = 0; c < 4; ++c)
    {
        out.v[c] = v.v[0] * m.r[0].v[c] + v.v[1] * m.r[1].v[c] + v.v[2] * m.r[2].v[c] + v.v[3] * m.r[3].v[c];
    }
    return out;
}

inline XMMATRIX XMLoadFloat4x4(const XMFLOAT4X4* src)
{
    XMMATRIX out{};
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out.r[r].v[c] = src->m[r][c];
    return out;
}

inline void XMStoreFloat4x4(XMFLOAT4X4* dst, FXMMATRIX src)
{
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            dst->m[r][c] = src.r[r].v[c];
}

inline XMMATRIX XMMatrixIdentity()
{
    XMMATRIX m{};
    m.r[0] = {{1.0f, 0.0f, 0.0f, 0.0f}};
    m.r[1] = {{0.0f, 1.0f, 0.0f, 0.0f}};
    m.r[2] = {{0.0f, 0.0f, 1.0f, 0.0f}};
    m.r[3] = {{0.0f, 0.0f, 0.0f, 1.0f}};
    return m;
}

inline XMMATRIX XMMatrixScaling(float sx, float sy, float sz)
{
    XMMATRIX m{};
    m.r[0] = {{sx, 0.0f, 0.0f, 0.0f}};
    m.r[1] = {{0.0f, sy, 0.0f, 0.0f}};
    m.r[2] = {{0.0f, 0.0f, sz, 0.0f}};
    m.r[3] = {{0.0f, 0.0f, 0.0f, 1.0f}};
    return m;
}

inline XMMATRIX XMMatrixTranspose(FXMMATRIX m)
{
    XMMATRIX out{};
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out.r[r].v[c] = m.r[c].v[r];
    return out;
}

inline XMMATRIX operator*(FXMMATRIX a, FXMMATRIX b)
{
    XMMATRIX out{};
    for (int r = 0; r < 4; ++r)
    {
        for (int c = 0; c < 4; ++c)
        {
            out.r[r].v[c] =
                a.r[r].v[0] * b.r[0].v[c] +
                a.r[r].v[1] * b.r[1].v[c] +
                a.r[r].v[2] * b.r[2].v[c] +
                a.r[r].v[3] * b.r[3].v[c];
        }
    }
    return out;
}

inline bool XMMatrixIsNaN(FXMMATRIX m)
{
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            if (std::isnan(m.r[r].v[c])) return true;
    return false;
}

inline bool XMMatrixIsInfinite(FXMMATRIX m)
{
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            if (std::isinf(m.r[r].v[c])) return true;
    return false;
}

inline XMMATRIX XMMatrixInverse(XMVECTOR* determinant, FXMMATRIX src)
{
    double m[16];
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            m[r * 4 + c] = src.r[r].v[c];

    double inv[16];
    inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];

    const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
    if (determinant)
    {
        const float df = static_cast<float>(det);
        *determinant = XMVECTOR{{df, df, df, df}};
    }
    XMMATRIX out{};
    if (std::abs(det) < 1e-24)
    {
        const float inf = std::numeric_limits<float>::infinity();
        for (int r = 0; r < 4; ++r)
            out.r[r] = {{inf, inf, inf, inf}};
        return out;
    }
    const double inv_det = 1.0 / det;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out.r[r].v[c] = static_cast<float>(inv[r * 4 + c] * inv_det);
    return out;
}

inline XMVECTOR XMQuaternionDot(FXMVECTOR q0, FXMVECTOR q1)
{
    const float d = q0.v[0] * q1.v[0] + q0.v[1] * q1.v[1] + q0.v[2] * q1.v[2] + q0.v[3] * q1.v[3];
    return XMVECTOR{{d, d, d, d}};
}

inline XMVECTOR XMQuaternionNormalize(FXMVECTOR q)
{
    const float len = std::sqrt(q.v[0] * q.v[0] + q.v[1] * q.v[1] + q.v[2] * q.v[2] + q.v[3] * q.v[3]);
    if (len < 1e-12f) return XMVECTOR{{0.0f, 0.0f, 0.0f, 1.0f}};
    const float inv = 1.0f / len;
    return XMVECTOR{{q.v[0] * inv, q.v[1] * inv, q.v[2] * inv, q.v[3] * inv}};
}

inline XMVECTOR XMQuaternionSlerp(FXMVECTOR q0, FXMVECTOR q1, float t)
{
    float dot = q0.v[0] * q1.v[0] + q0.v[1] * q1.v[1] + q0.v[2] * q1.v[2] + q0.v[3] * q1.v[3];
    XMVECTOR target = q1;
    if (dot < 0.0f)
    {
        dot = -dot;
        target = XMVectorNegate(q1);
    }
    if (dot > 0.9995f)
    {
        return XMQuaternionNormalize(XMVectorLerp(q0, target, t));
    }
    const float clamped = dot < -1.0f ? -1.0f : (dot > 1.0f ? 1.0f : dot);
    const float omega = std::acos(clamped);
    const float sin_omega = std::sin(omega);
    const float s0 = std::sin((1.0f - t) * omega) / sin_omega;
    const float s1 = std::sin(t * omega) / sin_omega;
    return XMVECTOR{{
        q0.v[0] * s0 + target.v[0] * s1,
        q0.v[1] * s0 + target.v[1] * s1,
        q0.v[2] * s0 + target.v[2] * s1,
        q0.v[3] * s0 + target.v[3] * s1,
    }};
}

inline XMVECTOR XMQuaternionRotationMatrix(FXMMATRIX m)
{
    const float m00 = m.r[0].v[0], m01 = m.r[0].v[1], m02 = m.r[0].v[2];
    const float m10 = m.r[1].v[0], m11 = m.r[1].v[1], m12 = m.r[1].v[2];
    const float m20 = m.r[2].v[0], m21 = m.r[2].v[1], m22 = m.r[2].v[2];
    const float trace = m00 + m11 + m22;
    XMVECTOR q{};
    if (trace > 0.0f)
    {
        const float s = std::sqrt(trace + 1.0f) * 2.0f;
        q.v[3] = 0.25f * s;
        q.v[0] = (m12 - m21) / s;
        q.v[1] = (m20 - m02) / s;
        q.v[2] = (m01 - m10) / s;
    }
    else if (m00 > m11 && m00 > m22)
    {
        const float s = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        q.v[3] = (m12 - m21) / s;
        q.v[0] = 0.25f * s;
        q.v[1] = (m01 + m10) / s;
        q.v[2] = (m20 + m02) / s;
    }
    else if (m11 > m22)
    {
        const float s = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        q.v[3] = (m20 - m02) / s;
        q.v[0] = (m01 + m10) / s;
        q.v[1] = 0.25f * s;
        q.v[2] = (m12 + m21) / s;
    }
    else
    {
        const float s = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        q.v[3] = (m01 - m10) / s;
        q.v[0] = (m20 + m02) / s;
        q.v[1] = (m12 + m21) / s;
        q.v[2] = 0.25f * s;
    }
    return XMQuaternionNormalize(q);
}

inline XMMATRIX XMMatrixRotationQuaternion(FXMVECTOR q_in)
{
    const XMVECTOR q = XMQuaternionNormalize(q_in);
    const float x = q.v[0], y = q.v[1], z = q.v[2], w = q.v[3];
    const float xx = x * x, yy = y * y, zz = z * z;
    const float xy = x * y, xz = x * z, yz = y * z;
    const float wx = w * x, wy = w * y, wz = w * z;

    XMMATRIX m{};
    m.r[0] = {{1.0f - 2.0f * (yy + zz), 2.0f * (xy + wz), 2.0f * (xz - wy), 0.0f}};
    m.r[1] = {{2.0f * (xy - wz), 1.0f - 2.0f * (xx + zz), 2.0f * (yz + wx), 0.0f}};
    m.r[2] = {{2.0f * (xz + wy), 2.0f * (yz - wx), 1.0f - 2.0f * (xx + yy), 0.0f}};
    m.r[3] = {{0.0f, 0.0f, 0.0f, 1.0f}};
    return m;
}

inline XMMATRIX XMMatrixAffineTransformation(FXMVECTOR scaling, FXMVECTOR rotation_origin, FXMVECTOR rotation_quaternion, FXMVECTOR translation)
{
    const XMMATRIX s = XMMatrixScaling(scaling.v[0], scaling.v[1], scaling.v[2]);
    const XMMATRIX r = XMMatrixRotationQuaternion(rotation_quaternion);
    XMMATRIX out = s * r;
    if (rotation_origin.v[0] != 0.0f || rotation_origin.v[1] != 0.0f || rotation_origin.v[2] != 0.0f)
    {
        const XMVECTOR neg_o = XMVectorNegate(rotation_origin);
        const XMVECTOR rot_o = XMVector4Transform(XMVECTOR{{neg_o.v[0], neg_o.v[1], neg_o.v[2], 0.0f}}, r);
        out.r[3].v[0] += rot_o.v[0] + rotation_origin.v[0];
        out.r[3].v[1] += rot_o.v[1] + rotation_origin.v[1];
        out.r[3].v[2] += rot_o.v[2] + rotation_origin.v[2];
    }
    out.r[3].v[0] += translation.v[0];
    out.r[3].v[1] += translation.v[1];
    out.r[3].v[2] += translation.v[2];
    out.r[3].v[3] = 1.0f;
    return out;
}

inline bool XMMatrixDecompose(XMVECTOR* out_scale, XMVECTOR* out_rot_quat, XMVECTOR* out_trans, FXMMATRIX m)
{
    if (!out_scale || !out_rot_quat || !out_trans) return false;
    *out_trans = XMVECTOR{{m.r[3].v[0], m.r[3].v[1], m.r[3].v[2], 0.0f}};

    float sx = std::sqrt(m.r[0].v[0] * m.r[0].v[0] + m.r[0].v[1] * m.r[0].v[1] + m.r[0].v[2] * m.r[0].v[2]);
    float sy = std::sqrt(m.r[1].v[0] * m.r[1].v[0] + m.r[1].v[1] * m.r[1].v[1] + m.r[1].v[2] * m.r[1].v[2]);
    float sz = std::sqrt(m.r[2].v[0] * m.r[2].v[0] + m.r[2].v[1] * m.r[2].v[1] + m.r[2].v[2] * m.r[2].v[2]);
    if (sx < 1e-6f || sy < 1e-6f || sz < 1e-6f) return false;

    XMMATRIX rot = XMMatrixIdentity();
    for (int c = 0; c < 3; ++c)
    {
        rot.r[0].v[c] = m.r[0].v[c] / sx;
        rot.r[1].v[c] = m.r[1].v[c] / sy;
        rot.r[2].v[c] = m.r[2].v[c] / sz;
    }

    // Check determinant for reflection
    const float det3 =
        rot.r[0].v[0] * (rot.r[1].v[1] * rot.r[2].v[2] - rot.r[1].v[2] * rot.r[2].v[1]) -
        rot.r[0].v[1] * (rot.r[1].v[0] * rot.r[2].v[2] - rot.r[1].v[2] * rot.r[2].v[0]) +
        rot.r[0].v[2] * (rot.r[1].v[0] * rot.r[2].v[1] - rot.r[1].v[1] * rot.r[2].v[0]);
    if (det3 < 0.0f)
    {
        sx = -sx;
        for (int c = 0; c < 3; ++c) rot.r[0].v[c] = -rot.r[0].v[c];
    }

    // Orthonormalize (Gram-Schmidt) so slightly sheared matrices yield a clean rotation
    auto normalize3 = [](XMVECTOR& v) -> bool
    {
        const float l = std::sqrt(v.v[0] * v.v[0] + v.v[1] * v.v[1] + v.v[2] * v.v[2]);
        if (l < 1e-6f) return false;
        v.v[0] /= l; v.v[1] /= l; v.v[2] /= l;
        return true;
    };
    auto dot3 = [](const XMVECTOR& a, const XMVECTOR& b)
    {
        return a.v[0] * b.v[0] + a.v[1] * b.v[1] + a.v[2] * b.v[2];
    };
    if (!normalize3(rot.r[0])) return false;
    const float d01 = dot3(rot.r[0], rot.r[1]);
    for (int c = 0; c < 3; ++c) rot.r[1].v[c] -= d01 * rot.r[0].v[c];
    if (!normalize3(rot.r[1])) return false;
    // Cross r0 x r1 -> r2 (right-handed basis matching positive det3)
    rot.r[2].v[0] = rot.r[0].v[1] * rot.r[1].v[2] - rot.r[0].v[2] * rot.r[1].v[1];
    rot.r[2].v[1] = rot.r[0].v[2] * rot.r[1].v[0] - rot.r[0].v[0] * rot.r[1].v[2];
    rot.r[2].v[2] = rot.r[0].v[0] * rot.r[1].v[1] - rot.r[0].v[1] * rot.r[1].v[0];
    if (!normalize3(rot.r[2])) return false;

    *out_scale = XMVECTOR{{sx, sy, sz, 0.0f}};
    *out_rot_quat = XMQuaternionRotationMatrix(rot);
    return true;
}

} // namespace DirectX
