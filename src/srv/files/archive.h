#pragma once

#include <initrd/initrd.h>

namespace fileservice {

using NodeId                         = uint32_t;
constexpr NodeId ROOT                = 1;
constexpr size_t MAX_ARCHIVE_ENTRIES = 4096;

struct Node {
    initrd::Entry entry;
    NodeId parent;
    NodeId first_child;
    NodeId last_child;
    NodeId next;
    uint16_t name_offset;
    size_t capacity;  // Allocated byte capacity for writable nodes.
};

// One filesystem instance. A RAM tree owns its bytes; an initrd tree borrows
// its immutable archive mapping. Node IDs remain valid for the instance's lifetime.
class NodeStore {
   public:
    NodeStore() = default;
    ~NodeStore();
    NodeStore(const NodeStore&)            = delete;
    NodeStore& operator=(const NodeStore&) = delete;

    bool initialize_ram();
    bool load(const void* bytes, size_t size);
    const Node& node(NodeId id) const { return nodes_[id]; }
    bool contains(NodeId id) const { return id != 0 && id < count_; }
    bool writable() const { return ram_; }
    uint32_t lookup(NodeId base, const char* path, size_t length, NodeId& found) const;
    uint32_t create(NodeId parent, const char* name, size_t length, NodeId& created);
    uint32_t write(NodeId id, uint64_t offset, const char* bytes, size_t length);

   private:
    Node* nodes_     = nullptr;
    NodeId count_    = 0;
    bool ram_        = false;
    size_t capacity_ = 0;
};

}  // namespace fileservice
