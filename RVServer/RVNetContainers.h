#pragma once
// rVclient - views of the game's own replication containers (self-host build).
//
// Server.dll reads two engine structures in place, inside the game's memory:
//   - the net driver's network object list (three hashed sets of shared pointers), walked every replication tick;
//   - the shared pointer the net driver keeps to that list.
// Nothing here allocates, grows or frees engine memory. The types only describe the byte layout the game uses so the
// server can read it, plus a free-slot unlink for completeness. Layout (x64, checked by the static_asserts below):
//
//   TSharedPtr<T>   { T* Object; int32 SharedReferenceCount; int32 WeakReferenceCount; }          16 bytes
//   slot array      { Slot* Data; int32 Num; int32 Max; }                                           16 bytes
//   bit flags       { uint32 Inline[4]; uint32* Heap; int32 NumBits; int32 MaxBits; }               32 bytes
//                   (the words live in Inline until the game moves them to Heap; Heap != null = use Heap)
//   sparse slots    { slot array; bit flags; int32 FirstFree; int32 NumFree; }                      56 bytes
//                   (a used slot holds an element; a free slot holds { int32 PrevFree; int32 NextFree; })
//   TSet<E>         { sparse slots of { E Value; int32 HashNext; int32 HashBucket; };
//                     int32 HashInline; int32* HashHeap; int32 HashSize; }                          80 bytes
//
// Written for rVclient (GPL-3.0). The member names dllmain.cpp uses (Object, SharedReferenceCount,
// WeakReferenceCount, Num, IsIndexValid, operator[], Remove, range-for) are kept so the same server code compiles.

#include <Windows.h>
#include <cstddef>
#include <cstdint>
#include <intrin.h>

namespace rvnet
{
    // ---- shared pointer: the object pointer the game stores, followed by its two reference counts ----
    template <class T>
    struct SharedPtr
    {
        T* Object = nullptr;
        int32_t SharedReferenceCount = 0;
        int32_t WeakReferenceCount = 0;

        T* Get() const { return Object; }
        T* operator->() const { return Object; }
        T& operator*() const { return *Object; }
        explicit operator bool() const { return Object != nullptr; }
    };

    // ---- allocation flags: one bit per slot, 1 = slot holds an element ----
    struct SlotFlags
    {
        uint32_t Inline[4];
        uint32_t* Heap;
        int32_t NumBits;
        int32_t MaxBits;

        const uint32_t* Words() const { return Heap ? Heap : Inline; }
        uint32_t* Words() { return Heap ? Heap : Inline; }

        bool Test(int32_t bit) const
        {
            if (bit < 0 || bit >= NumBits) return false;
            return (Words()[bit >> 5] >> (bit & 31)) & 1u;
        }
        void Clear(int32_t bit)
        {
            if (bit < 0 || bit >= NumBits) return;
            Words()[bit >> 5] &= ~(1u << (bit & 31));
        }
        // First set bit at or after `from`, or NumBits when there is none.
        int32_t NextSet(int32_t from) const
        {
            if (from < 0) from = 0;
            if (from >= NumBits) return NumBits;
            const uint32_t* w = Words();
            const int32_t lastWord = (NumBits - 1) >> 5;
            int32_t word = from >> 5;
            uint32_t bits = w[word] & (~0u << (from & 31));
            for (;;)
            {
                if (bits)
                {
                    unsigned long low;
                    _BitScanForward(&low, bits);
                    const int32_t at = (word << 5) + (int32_t)low;
                    return at < NumBits ? at : NumBits;
                }
                if (++word > lastWord) return NumBits;
                bits = w[word];
            }
        }
    };

    // ---- sparse slots: an array where removed entries become links in a free list ----
    template <class E>
    struct SparseSlots
    {
        union Slot
        {
            E Element;
            struct { int32_t PrevFree; int32_t NextFree; } Link;
            Slot() {}
            ~Slot() {}
        };

        Slot* Data;
        int32_t SlotCount;
        int32_t SlotMax;
        SlotFlags Used;
        int32_t FirstFree;
        int32_t NumFree;

        int32_t Num() const { return SlotCount - NumFree; }
        bool IsIndexValid(int32_t i) const { return i >= 0 && i < SlotCount && Used.Test(i); }
        E& At(int32_t i) { return Data[i].Element; }
        const E& At(int32_t i) const { return Data[i].Element; }

        // Turns slot i into the head of the free list (the hash buckets are not touched; the game rebuilds them).
        void RemoveAt(int32_t i)
        {
            if (!IsIndexValid(i)) return;
            if (NumFree) Data[FirstFree].Link.PrevFree = i;
            Data[i].Link.PrevFree = -1;
            Data[i].Link.NextFree = NumFree > 0 ? FirstFree : -1;
            FirstFree = i;
            ++NumFree;
            Used.Clear(i);
        }

        template <class Owner, class Ref>
        struct Iter
        {
            Owner* Slots;
            int32_t Index;
            Ref operator*() const { return Slots->Data[Index].Element; }
            Iter& operator++() { Index = Slots->Used.NextSet(Index + 1); return *this; }
            bool operator!=(const Iter& o) const { return Index < o.Index; }
            bool operator==(const Iter& o) const { return Index == o.Index; }
            int32_t GetIndex() const { return Index; }
        };
    };

    // ---- hashed set: the sparse slots carry { value, hash chain, hash bucket } ----
    template <class V>
    struct Set
    {
        struct Entry
        {
            V Value;
            int32_t HashNext;
            int32_t HashBucket;
        };
        using Slots = SparseSlots<Entry>;

        Slots Elements;
        int32_t HashInline;
        int32_t* HashHeap;
        int32_t HashSize;

        int32_t Num() const { return Elements.Num(); }
        bool IsIndexValid(int32_t i) const { return Elements.IsIndexValid(i); }
        V& operator[](int32_t i) { return Elements.At(i).Value; }
        const V& operator[](int32_t i) const { return Elements.At(i).Value; }
        bool Remove(int32_t i) { Elements.RemoveAt(i); return true; }

        struct Iterator
        {
            typename Slots::template Iter<Slots, Entry&> It;
            V& operator*() const { return (*It).Value; }
            V* operator->() const { return &(*It).Value; }
            Iterator& operator++() { ++It; return *this; }
            bool operator!=(const Iterator& o) const { return It != o.It; }
            bool operator==(const Iterator& o) const { return It == o.It; }
            int32_t GetIndex() const { return It.GetIndex(); }
        };
        struct ConstIterator
        {
            typename Slots::template Iter<const Slots, const Entry&> It;
            const V& operator*() const { return (*It).Value; }
            const V* operator->() const { return &(*It).Value; }
            ConstIterator& operator++() { ++It; return *this; }
            bool operator!=(const ConstIterator& o) const { return It != o.It; }
            bool operator==(const ConstIterator& o) const { return It == o.It; }
            int32_t GetIndex() const { return It.GetIndex(); }
        };

        Iterator begin() { return { { &Elements, Elements.Used.NextSet(0) } }; }
        Iterator end() { return { { &Elements, Elements.Used.NumBits } }; }
        ConstIterator begin() const { return { { &Elements, Elements.Used.NextSet(0) } }; }
        ConstIterator end() const { return { { &Elements, Elements.Used.NumBits } }; }

        bool Contains(const V& v) const
        {
            for (const V& e : *this) if (e == v) return true;
            return false;
        }
        int32_t Find(const V& v) const
        {
            for (auto it = begin(); it != end(); ++it) if (*it == v) return it.GetIndex();
            return -1;
        }
        bool Remove(const V& v)
        {
            const int32_t i = Find(v);
            if (i < 0) return false;
            Elements.RemoveAt(i);
            return true;
        }
    };

    // The byte layout must match the game's exactly.
    static_assert(sizeof(SharedPtr<int>) == 16, "shared pointer layout");
    static_assert(sizeof(SlotFlags) == 32 && offsetof(SlotFlags, Heap) == 16 && offsetof(SlotFlags, NumBits) == 24, "flag layout");
    static_assert(sizeof(SparseSlots<SharedPtr<int>>) == 56 && offsetof(SparseSlots<SharedPtr<int>>, Used) == 16 &&
                  offsetof(SparseSlots<SharedPtr<int>>, FirstFree) == 48, "slot layout");
    static_assert(sizeof(Set<SharedPtr<int>>::Entry) == 24, "set entry layout");
    static_assert(sizeof(Set<SharedPtr<int>>) == 80 && offsetof(Set<SharedPtr<int>>, HashInline) == 56 &&
                  offsetof(Set<SharedPtr<int>>, HashHeap) == 64 && offsetof(Set<SharedPtr<int>>, HashSize) == 72, "set layout");
    static_assert(sizeof(SparseSlots<Set<SharedPtr<int>>::Entry>::Slot) == 24, "slot size");
    static_assert(sizeof(SparseSlots<void*>::Slot) == 8, "small slot size");
}

// The names the server code uses.
template <class T> using TSharedPtr = rvnet::SharedPtr<T>;
template <class V> using TSet = rvnet::Set<V>;
