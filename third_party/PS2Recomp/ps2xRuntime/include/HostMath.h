#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

// The mathematics the guest gets from the host, computed the same way everywhere: C libraries differ between Windows
// versions and processors in the last bit, enough for two copies of a game to drift apart when they play together.
namespace HostMath
{
    namespace detail
    {
        // Within [-pi/4, pi/4]; the coefficients are those of fdlibm (Sun Microsystems, freely distributable).
        inline double sinKernel(double x)
        {
            const double z = x * x;
            return x + x * z * (-1.66666666666666324348e-01 + z * (8.33333333332248946124e-03 + z * (-1.98412698298579493134e-04 + z * (2.75573137070700676789e-06 + z * (-2.50507602534068634195e-08 + z * 1.58969099521155010221e-10)))));
        }
        inline double cosKernel(double x)
        {
            const double z = x * x;
            return 1.0 - 0.5 * z + z * z * (4.16666666666666019037e-02 + z * (-1.38888888888741095749e-03 + z * (2.48015872894767294178e-05 + z * (-2.75573143513906633035e-07 + z * (2.08757232129817482790e-09 + z * -1.13596475577881948265e-11)))));
        }
        inline int64_t reduce(double x, double &rest)
        {
            const double turns = x * 6.36619772367581382433e-01;
            const int64_t n = static_cast<int64_t>(turns + (turns < 0.0 ? -0.5 : 0.5));
            const double k = static_cast<double>(n);
            rest = (x - k * 1.57079632673412561417e+00) - k * 6.07710050650619224932e-11;
            return n;
        }
    }
    inline float sin(float value)
    {
        if (!(value > -1.0e9f && value < 1.0e9f))
            return 0.0f;
        double r;
        switch (detail::reduce(value, r) & 3)
        {
        case 0:
            return static_cast<float>(detail::sinKernel(r));
        case 1:
            return static_cast<float>(detail::cosKernel(r));
        case 2:
            return static_cast<float>(-detail::sinKernel(r));
        default:
            return static_cast<float>(-detail::cosKernel(r));
        }
    }
    inline float cos(float value)
    {
        if (!(value > -1.0e9f && value < 1.0e9f))
            return 1.0f;
        double r;
        switch (detail::reduce(value, r) & 3)
        {
        case 0:
            return static_cast<float>(detail::cosKernel(r));
        case 1:
            return static_cast<float>(-detail::sinKernel(r));
        case 2:
            return static_cast<float>(-detail::cosKernel(r));
        default:
            return static_cast<float>(detail::sinKernel(r));
        }
    }
    inline float tan(float value)
    {
        return sin(value) / cos(value);
    }
}
