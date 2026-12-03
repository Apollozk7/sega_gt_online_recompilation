#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace sgt
{

namespace detail
{

inline float angle_units_to_radians(int units)
{
    constexpr std::uint32_t k_pi_over_32768_bits = 0x38c90fdbu;
    float scale = 0.0f;
    std::memcpy(&scale, &k_pi_over_32768_bits, sizeof(scale));
    return float(unsigned(units) & 0xffffu) * scale;
}

inline void driver_axis_trig(int units, float& sine, float& cosine)
{
    const float radians = angle_units_to_radians(units);
    sine = float(std::sin(double(radians)));
    cosine = float(std::cos(double(radians)));
}

inline void driver_replace_row(std::array<float, 16>& matrix, int row, const float* values)
{
    for (int column = 0; column < 4; ++column)
    {
        matrix[row * 4 + column] = values[column];
    }
}

inline std::array<float, 16> driver_basis_identity()
{
    return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
}

inline void driver_yaw(std::array<float, 16>& matrix, int units)
{
    float sine = 0.0f;
    float cosine = 0.0f;
    driver_axis_trig(units, sine, cosine);
    float row0[4];
    float row2[4];
    for (int column = 0; column < 4; ++column)
    {
        row0[column] = cosine * matrix[column] - sine * matrix[8 + column];
        row2[column] = sine * matrix[column] + cosine * matrix[8 + column];
    }
    driver_replace_row(matrix, 0, row0);
    driver_replace_row(matrix, 2, row2);
}

inline void driver_pitch(std::array<float, 16>& matrix, int units)
{
    float sine = 0.0f;
    float cosine = 0.0f;
    driver_axis_trig(units, sine, cosine);
    float row1[4];
    float row2[4];
    for (int column = 0; column < 4; ++column)
    {
        row1[column] = cosine * matrix[4 + column] + sine * matrix[8 + column];
        row2[column] = -sine * matrix[4 + column] + cosine * matrix[8 + column];
    }
    driver_replace_row(matrix, 1, row1);
    driver_replace_row(matrix, 2, row2);
}

inline void driver_roll(std::array<float, 16>& matrix, int units)
{
    float sine = 0.0f;
    float cosine = 0.0f;
    driver_axis_trig(units, sine, cosine);
    float row0[4];
    float row1[4];
    for (int column = 0; column < 4; ++column)
    {
        row0[column] = cosine * matrix[column] + sine * matrix[4 + column];
        row1[column] = -sine * matrix[column] + cosine * matrix[4 + column];
    }
    driver_replace_row(matrix, 0, row0);
    driver_replace_row(matrix, 1, row1);
}

inline void driver_transform(const std::array<float, 16>& matrix, float x, float y, float z,
                             float& out_x, float& out_y, float& out_z)
{
    out_x = ((x * matrix[0] + matrix[12]) + y * matrix[4]) + z * matrix[8];
    out_y = ((x * matrix[1] + matrix[13]) + y * matrix[5]) + z * matrix[9];
    out_z = ((x * matrix[2] + matrix[14]) + y * matrix[6]) + z * matrix[10];
}

} // namespace detail

struct DriverEye
{
    std::array<float, 3> position;
    std::array<int, 3> angles;
};

inline DriverEye driver_eye(const std::array<float, 3>& position,
                            const std::array<int, 3>& angles,
                            float height, float front_distance)
{
    auto basis = detail::driver_basis_identity();
    detail::driver_roll(basis, angles[2]);
    detail::driver_yaw(basis, angles[1]);
    detail::driver_pitch(basis, angles[0]);
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    detail::driver_transform(basis, 0, height, front_distance * 0.8f, x, y, z);
    return {{position[0] + x, position[1] + y, position[2] + z},
            {-128 - angles[0], angles[1] + 32768, -angles[2]}};
}

inline std::array<float, 6> driver_camera_vectors(const std::array<int, 3>& angles)
{
    auto basis = detail::driver_basis_identity();
    // Match FUN_0002fe10 (Rz * Rx * Ry in row-vector convention: yaw, then pitch, then roll).
    detail::driver_yaw(basis, angles[1]);
    detail::driver_pitch(basis, angles[0]);
    detail::driver_roll(basis, angles[2]);
    std::array<float, 6> vectors{};
    detail::driver_transform(basis, 0, 0, -1, vectors[0], vectors[1], vectors[2]);
    detail::driver_transform(basis, 0, 1, 0, vectors[3], vectors[4], vectors[5]);
    return vectors;
}

inline DriverEye rigid_hood_camera_pose(const std::array<float, 16>& car_matrix,
                                        float hood_y, float hood_z, float tilt_radians)
{
    // car_matrix is body + 0x100 (row-vector car-to-world):
    //   row 0 = car right (+X), row 1 = car up (+Y), row 2 = car forward (+Z), row 3 = world pos.
    const std::array<float, 3> pos{
        car_matrix[12] + hood_y * car_matrix[4] + hood_z * car_matrix[8],
        car_matrix[13] + hood_y * car_matrix[5] + hood_z * car_matrix[9],
        car_matrix[14] + hood_y * car_matrix[6] + hood_z * car_matrix[10]};
    // Desired camera-to-world rotation in FUN_0002fe10 convention (camera looks along -Z):
    //   R_cam = Rx(-tilt) * Ry(pi) * R_car
    //   row 0 = -R_car[0]
    //   row 1 =  cos(tilt) * R_car[1] + sin(tilt) * R_car[2]
    //   row 2 =  sin(tilt) * R_car[1] - cos(tilt) * R_car[2]
    const float ct = std::cos(tilt_radians);
    const float st = std::sin(tilt_radians);
    const std::array<float, 3> r0{-car_matrix[0], -car_matrix[1], -car_matrix[2]};
    const std::array<float, 3> r1{
        ct * car_matrix[4] + st * car_matrix[8],
        ct * car_matrix[5] + st * car_matrix[9],
        ct * car_matrix[6] + st * car_matrix[10]};
    const std::array<float, 3> r2{
        st * car_matrix[4] - ct * car_matrix[8],
        st * car_matrix[5] - ct * car_matrix[9],
        st * car_matrix[6] - ct * car_matrix[10]};
    // Exact Z-X-Y Euler decomposition for FUN_0002fe10 (Rz(roll) * Rx(pitch) * Ry(yaw)):
    //   row 2 = [cos(p)*sin(y), -sin(p), cos(p)*cos(y)]
    //   col 1 = [sin(r)*cos(p), cos(r)*cos(p), -sin(p)]
    const float pitch = std::asin(std::clamp(-r2[1], -1.0f, 1.0f));
    const float yaw = std::atan2(r2[0], r2[2]);
    const float roll = std::atan2(r0[1], r1[1]);
    static constexpr double k_rad_to_units = 65536.0 / 6.28318530717958647692;
    const auto to_units = [](float rad) -> int {
        return int(std::lround(double(rad) * k_rad_to_units)) & 0xffff;
    };
    return {pos, {to_units(pitch), to_units(yaw), to_units(roll)}};
}

inline DriverEye update_driver_eye(const std::array<float, 3>& position,
                                   const std::array<int, 3>& angles,
                                   float height, float front_distance, float ground,
                                   float damping_front, float damping_rear,
                                   const std::array<float, 4>& suspension,
                                   float& previous_suspension, float& bob)
{
    auto result = driver_eye(position, angles, height, front_distance);
    result.position[1] = std::max(result.position[1], ground);
    const float damping = std::clamp((damping_rear + damping_front) * 0.5f * -0.0125f + 0.875f, 0.0f, 0.5f);
    const float average = ((suspension[3] + suspension[2]) + suspension[1]) + suspension[0];
    const float next_suspension = average * 0.25f;
    bob = std::clamp(((next_suspension - previous_suspension) * 7.5f - bob) * (0.5f - damping) + bob,
                     -0.05f, 0.05f);
    previous_suspension = next_suspension;
    const auto offset = driver_eye({0, 0, 0}, angles, bob, 0);
    for (unsigned axis = 0; axis < 3; ++axis)
    {
        result.position[axis] += offset.position[axis];
    }
    return result;
}

} // namespace sgt
