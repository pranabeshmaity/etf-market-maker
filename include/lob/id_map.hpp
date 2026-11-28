#pragma once
// Open-addressing hash map: OrderId -> uint32 pool index.
//
// Why not std::unordered_map? It allocates a node per element and chases a
// pointer on every lookup. This map stores keys and values inline in one
// contiguous array (linear probing), so a lookup is usually a single cache
// line. Deletion uses backward-shift instead of tombstones, so probe
// sequences never degrade over a long trading day of adds and cancels.

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lob {

class IdMap {
 public:
  static constexpr std::uint64_t kEmptyKey = ~0ULL;  // reserved, cannot be used as an id

  explicit IdMap(std::size_t initial_capacity = 1024) { reset(initial_capacity); }

  std::size_t size() const noexcept { return size_; }
  std::size_t capacity() const noexcept { return slots_.size(); }

  // Returns pointer to the stored value, or nullptr if absent.
  std::uint32_t* find(std::uint64_t key) noexcept {
    std::size_t i = home(key);
    while (true) {
      Slot& s = slots_[i];
      if (s.key == key) return &s.value;
      if (s.key == kEmptyKey) return nullptr;
      i = (i + 1) & mask_;
    }
  }
  const std::uint32_t* find(std::uint64_t key) const noexcept {
    return const_cast<IdMap*>(this)->find(key);
  }

  // Inserts key -> value. Returns false if the key already exists.
  bool insert(std::uint64_t key, std::uint32_t value) {
    assert(key != kEmptyKey);
    if ((size_ + 1) * 2 > slots_.size()) grow();  // keep load factor <= 0.5
    std::size_t i = home(key);
    while (true) {
      Slot& s = slots_[i];
      if (s.key == kEmptyKey) {
        s.key = key;
        s.value = value;
        ++size_;
        return true;
      }
      if (s.key == key) return false;
      i = (i + 1) & mask_;
    }
  }

  // Removes key. Returns false if absent.
  bool erase(std::uint64_t key) noexcept {
    std::uint32_t ignored;
    return take(key, ignored);
  }

  // Removes key and returns its value through `out` in a single probe
  // sequence. Returns false if absent.
  bool take(std::uint64_t key, std::uint32_t& out) noexcept {
    std::size_t i = home(key);
    while (true) {
      if (slots_[i].key == key) break;
      if (slots_[i].key == kEmptyKey) return false;
      i = (i + 1) & mask_;
    }
    out = slots_[i].value;
    // Backward-shift deletion: pull later entries of the same cluster into
    // the hole whenever their home slot is not inside (hole, j].
    std::size_t hole = i;
    std::size_t j = i;
    while (true) {
      j = (j + 1) & mask_;
      if (slots_[j].key == kEmptyKey) break;
      const std::size_t h = home(slots_[j].key);
      const bool in_range = (hole <= j) ? (h > hole && h <= j) : (h > hole || h <= j);
      if (!in_range) {
        slots_[hole] = slots_[j];
        hole = j;
      }
    }
    slots_[hole].key = kEmptyKey;
    --size_;
    return true;
  }

  void clear() noexcept {
    for (Slot& s : slots_) s.key = kEmptyKey;
    size_ = 0;
  }

 private:
  struct Slot {
    std::uint64_t key;
    std::uint32_t value;
  };

  static std::uint64_t mix(std::uint64_t k) noexcept {  // murmur3 finalizer
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
  }
  std::size_t home(std::uint64_t key) const noexcept { return static_cast<std::size_t>(mix(key)) & mask_; }

  void reset(std::size_t cap) {
    std::size_t c = 16;
    while (c < cap) c <<= 1;
    slots_.assign(c, Slot{kEmptyKey, 0});
    mask_ = c - 1;
    size_ = 0;
  }

  void grow() {
    std::vector<Slot> old;
    old.swap(slots_);
    reset(old.size() * 2);
    for (const Slot& s : old)
      if (s.key != kEmptyKey) insert(s.key, s.value);
  }

  std::vector<Slot> slots_;
  std::size_t mask_ = 0;
  std::size_t size_ = 0;
};

}  // namespace lob
