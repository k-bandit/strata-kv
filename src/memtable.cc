#include "memtable.h"

#include <cstring>
#include <new>

namespace strata {

char* Arena::allocate(std::size_t n) {
  constexpr std::size_t kAlign = alignof(std::max_align_t);
  constexpr std::size_t kBlock = 16 << 10;
  n = (n + kAlign - 1) / kAlign * kAlign;
  if (n > remaining_) {
    const std::size_t size = n > kBlock / 4 ? n : kBlock;
    blocks_.push_back(std::make_unique<std::max_align_t[]>(size / kAlign));
    char* block = reinterpret_cast<char*>(blocks_.back().get());
    used_.fetch_add(size, std::memory_order_relaxed);
    if (size == n) return block;  // Large items get their own block.
    cursor_ = block;
    remaining_ = size;
  }
  char* out = cursor_;
  cursor_ += n;
  remaining_ -= n;
  return out;
}

// Followed in memory by `height` atomic next pointers.
struct MemTable::Node {
  std::string_view key;
  std::string_view value;

  std::atomic<Node*>& next(int level) { return reinterpret_cast<std::atomic<Node*>*>(this + 1)[level]; }
};

MemTable::MemTable() : head_(new_node({}, {}, kMaxHeight)) {}

MemTable::Node* MemTable::new_node(std::string_view key, std::string_view value, int height) {
  using Link = std::atomic<Node*>;
  static_assert(sizeof(Node) % alignof(Link) == 0);
  char* mem = arena_.allocate(sizeof(Node) + sizeof(Link) * static_cast<std::size_t>(height));
  auto* node = new (mem) Node{key, value};
  for (int i = 0; i < height; ++i) new (&node->next(i)) Link(nullptr);
  return node;
}

int MemTable::random_height() {
  int h = 1;
  while (h < kMaxHeight && (rng_() >> 8) % 4 == 0) ++h;
  return h;
}

MemTable::Node* MemTable::find(std::string_view key, Node** prev) const {
  Node* x = head_;
  int level = height_.load(std::memory_order_relaxed) - 1;
  while (true) {
    Node* next = x->next(level).load(std::memory_order_acquire);
    if (next != nullptr && compare_internal(next->key, key) < 0) {
      x = next;
      continue;
    }
    if (prev != nullptr) prev[level] = x;
    if (level == 0) return next;
    --level;
  }
}

void MemTable::add(std::uint64_t seq, ValueType type, std::string_view key, std::string_view value) {
  const std::size_t klen = key.size() + 8;
  char* mem = arena_.allocate(klen + value.size());
  const std::string ikey = make_internal_key(key, seq, type);
  std::memcpy(mem, ikey.data(), klen);
  if (!value.empty()) std::memcpy(mem + klen, value.data(), value.size());

  Node* prev[kMaxHeight];
  find(ikey, prev);
  const int height = random_height();
  const int current = height_.load(std::memory_order_relaxed);
  if (height > current) {
    for (int i = current; i < height; ++i) prev[i] = head_;
    // A reader that sees the new height early just finds null links at the top.
    height_.store(height, std::memory_order_relaxed);
  }
  Node* node = new_node({mem, klen}, {mem + klen, value.size()}, height);
  for (int i = 0; i < height; ++i) {
    node->next(i).store(prev[i]->next(i).load(std::memory_order_relaxed), std::memory_order_relaxed);
    prev[i]->next(i).store(node, std::memory_order_release);
  }
}

std::optional<LookupResult> MemTable::get(std::string_view key, std::uint64_t seq) const {
  const Node* n = find(make_seek_key(key, seq), nullptr);
  if (n == nullptr || user_key(n->key) != key) return std::nullopt;
  return LookupResult{type_of(n->key), std::string(n->value)};
}

bool MemTable::empty() const { return head_->next(0).load(std::memory_order_acquire) == nullptr; }

class MemTable::Iter final : public InternalIterator {
 public:
  explicit Iter(std::shared_ptr<const MemTable> table) : table_(std::move(table)) {}
  bool valid() const override { return node_ != nullptr; }
  void seek_to_first() override { node_ = table_->head_->next(0).load(std::memory_order_acquire); }
  void seek(std::string_view key) override { node_ = table_->find(key, nullptr); }
  void next() override { node_ = node_->next(0).load(std::memory_order_acquire); }
  std::string_view key() const override { return node_->key; }
  std::string_view value() const override { return node_->value; }

 private:
  std::shared_ptr<const MemTable> table_;
  Node* node_ = nullptr;
};

std::unique_ptr<InternalIterator> MemTable::iterator() const { return std::make_unique<Iter>(shared_from_this()); }

}  // namespace strata
