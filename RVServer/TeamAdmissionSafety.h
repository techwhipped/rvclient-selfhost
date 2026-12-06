#pragma once

namespace TeamAdmissionSafety {
// Compact an engine-owned pointer array without allocating/freeing its buffer,
// changing capacity, or dereferencing a member. Invalid metadata is left untouched.
template<class T>
int RemoveNullSlots(T** data, int& count, int capacity) noexcept {
    if (count < 0 || capacity < count || capacity < 0 || (count && !data)) return -1;
    const int before = count;
    int write = 0;
    for (int read = 0; read < before; ++read)
        if (data[read]) data[write++] = data[read];
    for (int i = write; i < before; ++i) data[i] = nullptr;
    count = write;
    return before - write;
}
}
