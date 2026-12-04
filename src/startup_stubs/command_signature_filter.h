// Device slot 41, CreateCommandSignature: which argument descriptions desktop D3D12 cannot create.
//
// The captured console argument type 0x69 is recognised before the desktop call. Other values are
// left to the desktop runtime, whose enumeration can grow beyond DISPATCH_MESH.
//
// The header has no Windows dependency: it works on any description type that has a `Type` member.
#pragma once

#include <cstddef>

namespace x2w_startup {
inline constexpr unsigned console_single_dispatch_type = 0x69;

inline constexpr bool console_single_dispatch(unsigned type, std::size_t count, unsigned stride,
                                              bool has_root, unsigned flags)
{
    return type == console_single_dispatch_type && count == 1 && stride == 12 && !has_root && !flags;
}

template <class Description>
inline bool has_console_indirect_arg_type(const Description* arguments, std::size_t count)
{
    if (!arguments) return false;
    for (std::size_t i = 0; i < count; ++i)
        if (static_cast<unsigned>(arguments[i].Type) == console_single_dispatch_type) return true;
    return false;
}
}  // namespace x2w_startup
