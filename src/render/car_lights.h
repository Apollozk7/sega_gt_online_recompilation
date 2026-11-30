#pragma once

namespace sgt
{
// Original 0x32c70 tests the unfiltered foot brake against 5 on the 0..255 scale.
constexpr bool brake_lamps_units(float pedal)
{
    return pedal > 5.f;
}

constexpr bool brake_lamps(float pedal)
{
    return brake_lamps_units(pedal * 255.f);
}

// Original course switch at 0x5a7e0 and lamp selection at 0x3fb50.
constexpr bool course_headlights(unsigned course)
{
    switch (course)
    {
    case 6:
    case 8:
    case 9:
    case 11:
    case 12:
    case 16:
    case 18:
    case 21:
    case 22:
    case 23:
    case 25:
    case 26:
    case 28:
    case 29:
    case 32:
    case 39:
        return false;
    default:
        return true;
    }
}

// Native option: sunset, dusk and night courses, judged from their original light banks and
// skies. These get lit lamps and projector beams even where the original left them dark.
constexpr bool evening_course(unsigned course)
{
    switch (course)
    {
    case 6:
    case 9:
    case 11:
    case 16:
    case 19:
    case 21:
    case 23:
    case 25:
    case 26:
    case 28:
    case 34:
    case 38:
    case 39:
        return true;
    default:
        return false;
    }
}

constexpr unsigned car_lamp_state(bool headlights, bool braking)
{
    return unsigned(headlights) * 2 + unsigned(braking);
}

constexpr bool car_lamp_visible(unsigned states, bool headlights, bool braking)
{
    return !states || (states & (1u << car_lamp_state(headlights, braking)));
}
} // namespace sgt
