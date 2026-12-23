#pragma once

#include <algorithm>
#include <array>
#include <cmath>

#include "../gfx.h"

namespace gfx_bgfx {

    inline Mat4 mat4_identity() {
        return matrix_scale(1, 1, 1);
    }

    inline std::array<float, 16> to_bgfx(const Mat4& m) { // column-major floats, like rlMatrixToFloat
        return {m.m0, m.m1, m.m2, m.m3, m.m4, m.m5, m.m6, m.m7, m.m8, m.m9, m.m10, m.m11, m.m12, m.m13, m.m14, m.m15};
    }

    inline Mat4 from_gltf(const float* f) { // cgltf column-major floats
        Mat4 m;
        m.m0 = f[0], m.m1 = f[1], m.m2 = f[2], m.m3 = f[3];
        m.m4 = f[4], m.m5 = f[5], m.m6 = f[6], m.m7 = f[7];
        m.m8 = f[8], m.m9 = f[9], m.m10 = f[10], m.m11 = f[11];
        m.m12 = f[12], m.m13 = f[13], m.m14 = f[14], m.m15 = f[15];
        return m;
    }

    inline Mat4 matrix_transpose(const Mat4& m) {
        Mat4 r;
        r.m0 = m.m0, r.m1 = m.m4, r.m2 = m.m8, r.m3 = m.m12;
        r.m4 = m.m1, r.m5 = m.m5, r.m6 = m.m9, r.m7 = m.m13;
        r.m8 = m.m2, r.m9 = m.m6, r.m10 = m.m10, r.m11 = m.m14;
        r.m12 = m.m3, r.m13 = m.m7, r.m14 = m.m11, r.m15 = m.m15;
        return r;
    }

    // raymath MatrixInvert
    inline Mat4 matrix_invert(const Mat4& mat) {
        const float a00 = mat.m0, a01 = mat.m1, a02 = mat.m2, a03 = mat.m3;
        const float a10 = mat.m4, a11 = mat.m5, a12 = mat.m6, a13 = mat.m7;
        const float a20 = mat.m8, a21 = mat.m9, a22 = mat.m10, a23 = mat.m11;
        const float a30 = mat.m12, a31 = mat.m13, a32 = mat.m14, a33 = mat.m15;
        const float b00 = a00 * a11 - a01 * a10, b01 = a00 * a12 - a02 * a10, b02 = a00 * a13 - a03 * a10;
        const float b03 = a01 * a12 - a02 * a11, b04 = a01 * a13 - a03 * a11, b05 = a02 * a13 - a03 * a12;
        const float b06 = a20 * a31 - a21 * a30, b07 = a20 * a32 - a22 * a30, b08 = a20 * a33 - a23 * a30;
        const float b09 = a21 * a32 - a22 * a31, b10 = a21 * a33 - a23 * a31, b11 = a22 * a33 - a23 * a32;
        const float inv = 1.0f / (b00 * b11 - b01 * b10 + b02 * b09 + b03 * b08 - b04 * b07 + b05 * b06);
        Mat4 r;
        r.m0 = (a11 * b11 - a12 * b10 + a13 * b09) * inv;
        r.m1 = (-a01 * b11 + a02 * b10 - a03 * b09) * inv;
        r.m2 = (a31 * b05 - a32 * b04 + a33 * b03) * inv;
        r.m3 = (-a21 * b05 + a22 * b04 - a23 * b03) * inv;
        r.m4 = (-a10 * b11 + a12 * b08 - a13 * b07) * inv;
        r.m5 = (a00 * b11 - a02 * b08 + a03 * b07) * inv;
        r.m6 = (-a30 * b05 + a32 * b02 - a33 * b01) * inv;
        r.m7 = (a20 * b05 - a22 * b02 + a23 * b01) * inv;
        r.m8 = (a10 * b10 - a11 * b08 + a13 * b06) * inv;
        r.m9 = (-a00 * b10 + a01 * b08 - a03 * b06) * inv;
        r.m10 = (a30 * b04 - a31 * b02 + a33 * b00) * inv;
        r.m11 = (-a20 * b04 + a21 * b02 - a23 * b00) * inv;
        r.m12 = (-a10 * b09 + a11 * b07 - a12 * b06) * inv;
        r.m13 = (a00 * b09 - a01 * b07 + a02 * b06) * inv;
        r.m14 = (-a30 * b03 + a31 * b01 - a32 * b00) * inv;
        r.m15 = (a20 * b03 - a21 * b01 + a22 * b00) * inv;
        return r;
    }

    inline Vec3 v3_add(Vec3 a, Vec3 b) {
        return {a.x + b.x, a.y + b.y, a.z + b.z};
    }
    inline Vec3 v3_sub(Vec3 a, Vec3 b) {
        return {a.x - b.x, a.y - b.y, a.z - b.z};
    }
    inline Vec3 v3_mul(Vec3 a, Vec3 b) {
        return {a.x * b.x, a.y * b.y, a.z * b.z};
    }
    inline Vec3 v3_scale(Vec3 a, float s) {
        return {a.x * s, a.y * s, a.z * s};
    }
    inline float v3_dot(Vec3 a, Vec3 b) {
        return a.x * b.x + a.y * b.y + a.z * b.z;
    }
    inline Vec3 v3_cross(Vec3 a, Vec3 b) {
        return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    }
    inline Vec3 v3_lerp(Vec3 a, Vec3 b, float t) {
        return v3_add(a, v3_scale(v3_sub(b, a), t));
    }
    inline Vec3 v3_normalize(Vec3 v) {
        const float len = std::sqrt(v3_dot(v, v));
        return len == 0.0f ? v : v3_scale(v, 1.0f / len);
    }
    // the 3x3 part of m (normal transforms)
    inline Vec3 v3_transform_dir(Vec3 v, const Mat4& m) {
        return {m.m0 * v.x + m.m4 * v.y + m.m8 * v.z, m.m1 * v.x + m.m5 * v.y + m.m9 * v.z,
                m.m2 * v.x + m.m6 * v.y + m.m10 * v.z};
    }

    // raymath QuaternionMultiply
    inline Vec4 quat_mul(Vec4 a, Vec4 b) {
        return {a.x * b.w + a.w * b.x + a.y * b.z - a.z * b.y, a.y * b.w + a.w * b.y + a.z * b.x - a.x * b.z,
                a.z * b.w + a.w * b.z + a.x * b.y - a.y * b.x, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
    }

    // raymath Vector3RotateByQuaternion
    inline Vec3 quat_rotate(Vec3 v, Vec4 q) {
        return {v.x * (q.x * q.x + q.w * q.w - q.y * q.y - q.z * q.z) + v.y * (2 * q.x * q.y - 2 * q.w * q.z) +
                    v.z * (2 * q.x * q.z + 2 * q.w * q.y),
                v.x * (2 * q.w * q.z + 2 * q.x * q.y) + v.y * (q.w * q.w - q.x * q.x + q.y * q.y - q.z * q.z) +
                    v.z * (-2 * q.w * q.x + 2 * q.y * q.z),
                v.x * (-2 * q.w * q.y + 2 * q.x * q.z) + v.y * (2 * q.w * q.x + 2 * q.y * q.z) +
                    v.z * (q.w * q.w - q.x * q.x - q.y * q.y + q.z * q.z)};
    }

    // raymath QuaternionSlerp (with its nlerp for close rotations)
    inline Vec4 quat_slerp(Vec4 a, Vec4 b, float t) {
        float cos_half = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
        if (cos_half < 0) {
            b = {-b.x, -b.y, -b.z, -b.w};
            cos_half = -cos_half;
        }
        if (std::fabs(cos_half) >= 1.0f) {
            return a;
        }
        if (cos_half > 0.95f) {
            Vec4 r{a.x + t * (b.x - a.x), a.y + t * (b.y - a.y), a.z + t * (b.z - a.z), a.w + t * (b.w - a.w)};
            float len = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
            len = len == 0.0f ? 1.0f : 1.0f / len;
            return {r.x * len, r.y * len, r.z * len, r.w * len};
        }
        const float half = std::acos(cos_half), sin_half = std::sqrt(1.0f - cos_half * cos_half);
        if (std::fabs(sin_half) < 0.000001f) {
            return {a.x * 0.5f + b.x * 0.5f, a.y * 0.5f + b.y * 0.5f, a.z * 0.5f + b.z * 0.5f, a.w * 0.5f + b.w * 0.5f};
        }
        const float ra = std::sin((1 - t) * half) / sin_half, rb = std::sin(t * half) / sin_half;
        return {a.x * ra + b.x * rb, a.y * ra + b.y * rb, a.z * ra + b.z * rb, a.w * ra + b.w * rb};
    }

    // raymath QuaternionToMatrix
    inline Mat4 quat_to_matrix(Vec4 q) {
        Mat4 r = mat4_identity();
        const float a2 = q.x * q.x, b2 = q.y * q.y, c2 = q.z * q.z;
        const float ac = q.x * q.z, ab = q.x * q.y, bc = q.y * q.z;
        const float ad = q.w * q.x, bd = q.w * q.y, cd = q.w * q.z;
        r.m0 = 1 - 2 * (b2 + c2);
        r.m1 = 2 * (ab + cd);
        r.m2 = 2 * (ac - bd);
        r.m4 = 2 * (ab - cd);
        r.m5 = 1 - 2 * (a2 + c2);
        r.m6 = 2 * (bc + ad);
        r.m8 = 2 * (ac + bd);
        r.m9 = 2 * (bc - ad);
        r.m10 = 1 - 2 * (a2 + b2);
        return r;
    }

    // raymath QuaternionFromMatrix
    inline Vec4 quat_from_matrix(const Mat4& m) {
        const float w4 = m.m0 + m.m5 + m.m10, x4 = m.m0 - m.m5 - m.m10;
        const float y4 = m.m5 - m.m0 - m.m10, z4 = m.m10 - m.m0 - m.m5;
        int biggest = 0;
        float big4 = w4;
        if (x4 > big4) {
            big4 = x4;
            biggest = 1;
        }
        if (y4 > big4) {
            big4 = y4;
            biggest = 2;
        }
        if (z4 > big4) {
            big4 = z4;
            biggest = 3;
        }
        const float val = std::sqrt(big4 + 1.0f) * 0.5f, mult = 0.25f / val;
        switch (biggest) {
        case 0:
            return {(m.m6 - m.m9) * mult, (m.m8 - m.m2) * mult, (m.m1 - m.m4) * mult, val};
        case 1:
            return {val, (m.m1 + m.m4) * mult, (m.m8 + m.m2) * mult, (m.m6 - m.m9) * mult};
        case 2:
            return {(m.m1 + m.m4) * mult, val, (m.m6 + m.m9) * mult, (m.m8 - m.m2) * mult};
        default:
            return {(m.m8 + m.m2) * mult, (m.m6 + m.m9) * mult, val, (m.m1 - m.m4) * mult};
        }
    }

    // raymath MatrixDecompose
    inline Transform matrix_decompose(const Mat4& mat) {
        constexpr float eps = 1e-9f;
        Transform t;
        t.translation = {mat.m12, mat.m13, mat.m14};
        Vec3 c[3] = {{mat.m0, mat.m1, mat.m2}, {mat.m4, mat.m5, mat.m6}, {mat.m8, mat.m9, mat.m10}};
        float stab = eps;
        for (const Vec3& v : c) {
            stab = std::max({stab, std::fabs(v.x), std::fabs(v.y), std::fabs(v.z)});
        }
        for (Vec3& v : c) {
            v = v3_scale(v, 1.0f / stab);
        }
        Vec3 scl;
        scl.x = std::sqrt(v3_dot(c[0], c[0]));
        if (scl.x > eps) {
            c[0] = v3_scale(c[0], 1.0f / scl.x);
        }
        c[1] = v3_sub(c[1], v3_scale(c[0], v3_dot(c[0], c[1])));
        scl.y = std::sqrt(v3_dot(c[1], c[1]));
        if (scl.y > eps) {
            c[1] = v3_scale(c[1], 1.0f / scl.y);
        }
        c[2] = v3_sub(c[2], v3_scale(c[0], v3_dot(c[0], c[2])));
        c[2] = v3_sub(c[2], v3_scale(c[1], v3_dot(c[1], c[2])));
        scl.z = std::sqrt(v3_dot(c[2], c[2]));
        if (scl.z > eps) {
            c[2] = v3_scale(c[2], 1.0f / scl.z);
        }
        if (v3_dot(c[0], v3_cross(c[1], c[2])) < 0) {
            scl = v3_scale(scl, -1.0f);
            for (Vec3& v : c) {
                v = v3_scale(v, -1.0f);
            }
        }
        t.scale = v3_scale(scl, stab);
        Mat4 rot = mat4_identity();
        rot.m0 = c[0].x, rot.m4 = c[1].x, rot.m8 = c[2].x;
        rot.m1 = c[0].y, rot.m5 = c[1].y, rot.m9 = c[2].y;
        rot.m2 = c[0].z, rot.m6 = c[1].z, rot.m10 = c[2].z;
        t.rotation = quat_from_matrix(rot);
        return t;
    }

    // scale, then rotation, then translation (raylib's bone matrix order)
    inline Mat4 transform_matrix(const Transform& t) {
        return matrix_multiply(
            matrix_multiply(matrix_scale(t.scale.x, t.scale.y, t.scale.z), quat_to_matrix(t.rotation)),
            matrix_translate(t.translation.x, t.translation.y, t.translation.z));
    }

} // namespace gfx_bgfx
