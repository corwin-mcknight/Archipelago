#include <kernel/obj/entitlement.h>
#include <kernel/obj/port.h>
#include <kernel/sched/task.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>

// Hosted mutex contention cannot park a kernel thread. Use the same acquire/release
// contract with pthread scheduling. QEMU covers the real mutex, signal and port paths.
namespace kernel::synchronization {
mutex::~mutex() = default;
void mutex::lock() {
    while (m_state.exchange(1, ktl::memory_order::acquire)) { sched_yield(); }
}
void mutex::unlock() { m_state.store(0, ktl::memory_order::release); }
}  // namespace kernel::synchronization

void panic(const char* message) {
    fprintf(stderr, "%s\n", message);
    __builtin_trap();
}

namespace kernel::sched {
ktl::ref<Task> kernel_task() { __builtin_trap(); }
}  // namespace kernel::sched

namespace kernel::obj {
void object_signal_wake(Object*) { __builtin_trap(); }
void port_notify(Object*, uint32_t, uint32_t) { __builtin_trap(); }
ktl::result<void> Port::bind(ktl::ref<Object>, uint64_t, uint32_t) { __builtin_trap(); }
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
    return 0;
}
