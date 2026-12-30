#include <kernel/mm/slab_heap.h>
#include <kernel/obj/entitlement.h>
#include <kernel/obj/port.h>
#include <kernel/sched/task.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>

// Hosted mutex contention cannot park a kernel thread. Use the same acquire/release
// contract with pthread scheduling. Give spinlock guards per-thread preemption
// accounting while retaining the kernel's actual port lock and notification path.
namespace kernel::synchronization {
mutex::~mutex() = default;
void mutex::lock() {
    while (m_state.exchange(1, ktl::memory_order::acquire)) { sched_yield(); }
}
void mutex::unlock() { m_state.store(0, ktl::memory_order::release); }

static thread_local unsigned depth;
void preempt_disable() { ++depth; }
void preempt_enable() {
    if (depth == 0) { panic("unbalanced preemption guard"); }
    --depth;
}
bool preemption_disabled() { return depth != 0; }
}  // namespace kernel::synchronization

namespace kernel::mm {
void check_not_interrupt() {}
constexpr auto PAGE_ALIGN = static_cast<std::align_val_t>(KERNEL_MINIMUM_PAGE_SIZE);
uintptr_t heap_pages_alloc(size_t pages) {
    if (!pages || pages > SIZE_MAX / KERNEL_MINIMUM_PAGE_SIZE) { return 0; }
    return reinterpret_cast<uintptr_t>(::operator new(pages * KERNEL_MINIMUM_PAGE_SIZE, PAGE_ALIGN, std::nothrow));
}
void heap_pages_free(uintptr_t base, size_t) { ::operator delete(reinterpret_cast<void*>(base), PAGE_ALIGN); }
}  // namespace kernel::mm

void panic(const char* message) {
    fprintf(stderr, "%s\n", message);
    __builtin_trap();
}

namespace kernel::sched {
ktl::ref<Task> kernel_task() { __builtin_trap(); }
}  // namespace kernel::sched

namespace kernel::obj {
void object_signal_wake(Object*) {}  // No scheduler waiters on the host.
}  // namespace kernel::obj

namespace {
using namespace kernel::obj;

constexpr uint32_t ROUNDS = 10000;
constexpr abi_entitlement_rule READ{4, "read", 0, {}};
struct Race {
    EntitlementSet set;
    ktl::ref<Grant> source;
    ktl::atomic<uint32_t> ready{0}, done{0};
};

void* revoke(void* argument) {
    auto& race = *static_cast<Race*>(argument);
    for (uint32_t i = 1; i <= ROUNDS; ++i) {
        while (race.ready.load() != i) { sched_yield(); }
        race.source->revoke();
        race.done.store(i);
    }
    return nullptr;
}

struct Subscriptions {
    EntitlementSet set;
    ktl::atomic<bool> started{false};
};

void* change(void* argument) {
    auto& state = *static_cast<Subscriptions*>(argument);
    while (!state.started.load()) { sched_yield(); }
    for (uint32_t i = 0; i < ROUNDS; ++i) {
        auto grant = Grant::create(2, READ).unwrap();
        if (!state.set.add(grant)) { panic("failed to install watched grant"); }
        grant->revoke();
    }
    return nullptr;
}

// One slow reader stays subscribed under pressure. A second repeatedly removes
// the head binding while grants change and never gets packets after unbinding.
void race_subscriptions() {
    Subscriptions state;
    auto slow = ktl::make_ref<Port>(), transient = ktl::make_ref<Port>();
    if (!state.set.declare(1, READ, false) || !state.set.seal() || !state.set.watch(slow, 5)) {
        panic("failed to start watch");
    }
    pthread_t writer;
    if (pthread_create(&writer, nullptr, change, &state) != 0) { panic("failed to create grant worker"); }
    state.started.store(true);
    Port::Packet packet;
    for (uint32_t i = 0; i < ROUNDS; ++i) {
        if (!state.set.watch(transient, 6)) { panic("failed to subscribe"); }
        if ((i % 4) == 0) { sched_yield(); }
        if (transient->dequeue(packet) && (packet.key != 6 || packet.signals != ABI_ENTITLEMENT_SIGNAL_CHANGED)) {
            panic("invalid change packet");
        }
        if (i % 2) {
            // Let destruction race delivery too, without an explicit unbind.
            transient = ktl::make_ref<Port>();
            continue;
        }
        if (transient->unbind(6) != 1 || transient->dequeue(packet)) { panic("stale packet after unbind"); }
    }
    if (pthread_join(writer, nullptr) != 0) { panic("failed to join grant worker"); }
    if (!slow->dequeue(packet) || packet.key != 5 || packet.signals != ABI_ENTITLEMENT_SIGNAL_CHANGED ||
        slow->dequeue(packet)) {
        panic("expected one coalesced change packet");
    }
}
}  // namespace

int main() {
    Race race;
    if (!race.set.declare(1, READ, false) || !race.set.seal()) { return 1; }
    pthread_t worker;
    if (pthread_create(&worker, nullptr, revoke, &race) != 0) { return 1; }
    for (uint32_t i = 1; i <= ROUNDS; ++i) {
        race.source = Grant::create(2, READ).unwrap();
        auto leaf   = Grant::create(3, READ, race.source).unwrap();
        race.ready.store(i);
        auto added = race.set.add(leaf);
        if (!added && added.unwrap_err() != ktl::errc::rights_violation) { panic("grant installation failed"); }
        auto inherited = EntitlementSet::inherit(race.set).unwrap();
        auto declared  = inherited->declare(4, READ, true);
        if (!declared && declared.unwrap_err() != ktl::errc::rights_violation) { panic("inheritance failed"); }
        while (race.done.load() != i) { sched_yield(); }
        abi_entitlement_info info;
        if (race.set.inspect(0, info) || inherited->inspect(0, info) || Grant::inspect(leaf, info)) {
            panic("revoked lineage survived");
        }
    }
    if (pthread_join(worker, nullptr) != 0) { return 1; }
    printf("tsan: %u entitlement grant, inheritance and revocation races passed\n", ROUNDS);
    race_subscriptions();
    printf("tsan: %u concurrent grant change and subscription cycles passed\n", ROUNDS);
    return 0;
}
