#include <kernel/obj/entitlement.h>
#include <kernel/obj/event.h>
#include <kernel/obj/port.h>
#include <kernel/synchronization/mutex.h>

namespace kernel::obj {
namespace {

// Serializes ancestry checks with revocation, publication of branches and change packets.
// No handle-table lock or user memory access inside this critical section.
[[clang::no_destroy]] synchronization::mutex g_grant_lock;

bool valid(const abi_entitlement_rule& rule) {
    if (!rule.name_size || rule.name_size > sizeof(rule.name) || rule.scope_count > ABI_ENTITLEMENT_RULE_SCOPES) {
        return false;
    }
    for (uint32_t i = 0; i < rule.scope_count; ++i) {
        if (rule.scopes[i].size > ABI_ENTITLEMENT_SCOPE_BYTES) { return false; }
    }
    return true;
}

ktl::result<void> reserve(ktl::vector<GrantBranch>& branches, size_t count) {
    if (count > ABI_ENTITLEMENT_MAX_BRANCHES - branches.size()) { return ktl::err(ktl::errc::capacity_exhausted); }
    if (!branches.reserve(branches.size() + count)) { return ktl::err(ktl::errc::oom); }
    return ktl::result<void>::ok();
}

}  // namespace

EntitlementSet::Membership* EntitlementSet::s_watched = nullptr;

Grant::Grant(ObjectId issuer, const abi_entitlement_rule& rule, uint32_t kind, ktl::ref<Grant> parent)
    : Object(TYPE_ID), m_issuer(issuer), m_rule(rule), m_kind(kind), m_parent(ktl::move(parent)) {}

bool GrantBranch::append(const ktl::ref<Grant>& grant) {
    // Each derived grant was depth-checked when created. Flatten in source order.
    if (grant->m_parent && !append(grant->m_parent)) { return false; }
    if (count == ABI_ENTITLEMENT_MAX_SOURCES || grant->m_rule.scope_count > ABI_ENTITLEMENT_MAX_SCOPES - scopes) {
        return false;
    }
    links[count++] = grant;
    scopes += grant->m_rule.scope_count;
    return true;
}

bool GrantBranch::live() const {
    for (uint32_t i = 0; i < count; ++i) {
        const auto& grant = *links[i];
        if (grant.m_revoked) { return false; }
        for (uint32_t j = 0; j < grant.m_rule.scope_count; ++j) {
            if (!grant.m_rule.scopes[j].size) { return false; }
        }
    }
    return count != 0;
}

bool GrantBranch::contains(const Grant& grant) const {
    for (uint32_t i = 0; i < count; ++i) {
        if (links[i].get() == &grant) { return true; }
    }
    return false;
}

void GrantBranch::describe(abi_entitlement_info& info) const {
    // Never disclose padding or unused bytes from a different task's input rule.
    info           = {};
    info.name_size = leaf().m_rule.name_size;
    __builtin_memcpy(info.name, leaf().m_rule.name, info.name_size);
    info.grant_id     = leaf().id();
    info.source_count = count;
    for (uint32_t i = 0; i < count; ++i) {
        const auto& grant = *links[i];
        info.sources[i]   = {grant.id(), grant.m_issuer, grant.m_kind, grant.m_rule.scope_count};
        for (uint32_t j = 0; j < grant.m_rule.scope_count; ++j) {
            const auto& clause = grant.m_rule.scopes[j];
            auto& out          = info.scopes[info.scope_count++];
            out.size           = clause.size;
            __builtin_memcpy(out.bytes, clause.bytes, clause.size);
        }
    }
}

ktl::result<ktl::ref<Grant>> Grant::create(ObjectId issuer, const abi_entitlement_rule& rule, ktl::ref<Grant> parent) {
    if (!valid(rule)) { return ktl::err(ktl::errc::invalid_operation); }
    if (parent && parent->entitlement() != ktl::string_view(rule.name, rule.name_size)) {
        return ktl::err(ktl::errc::rights_violation);
    }
    auto grant = ktl::make_ref<Grant>(issuer, rule, parent ? ABI_ENTITLEMENT_DERIVED : ABI_ENTITLEMENT_GRANT, parent);
    if (!grant) { return ktl::err(ktl::errc::oom); }
    if (parent) {
        synchronization::lock_guard guard(g_grant_lock);
        GrantBranch branch;
        if (!branch.append(parent) || !branch.live()) { return ktl::err(ktl::errc::rights_violation); }
        if (branch.count == ABI_ENTITLEMENT_MAX_SOURCES ||
            rule.scope_count > ABI_ENTITLEMENT_MAX_SCOPES - branch.scopes) {
            return ktl::err(ktl::errc::capacity_exhausted);
        }
    }
    return ktl::result<ktl::ref<Grant>>::ok(ktl::move(grant));
}

bool Grant::inspect(const ktl::ref<Grant>& grant, abi_entitlement_info& info) {
    synchronization::lock_guard guard(g_grant_lock);
    GrantBranch branch;
    if (!branch.append(grant) || !branch.live()) { return false; }
    branch.describe(info);
    return true;
}

void Grant::revoke() {
    synchronization::lock_guard guard(g_grant_lock);
    if (m_revoked) { return; }
    m_revoked = true;
    for (auto* use = EntitlementSet::s_watched; use; use = use->next) {
        for (const auto& branch : use->active) {
            if (!branch.contains(*this)) { continue; }
            use->changed();
            break;
        }
    }
}

void EntitlementSet::Membership::changed() const {
    if (!changes) { return; }
    // One preallocated pending packet per port binding. Rearm even while a slow
    // subscriber has a coalesced packet waiting, so other subscribers see each edge.
    changes->signal_set(ABI_ENTITLEMENT_SIGNAL_CHANGED);
    changes->signal_clear(ABI_ENTITLEMENT_SIGNAL_CHANGED);
}

void EntitlementSet::Membership::prune() {
    for (size_t i = active.size(); i > 0; --i) {
        if (!active[i - 1].live()) { active.swap_remove(i - 1); }
    }
}

ktl::result<void> EntitlementSet::watch(const ktl::ref<Port>& port, uint64_t key) {
    synchronization::lock_guard guard(g_grant_lock);
    if (!m_use.changes) {
        auto event = ktl::make_ref<Event>();
        if (!event) { return ktl::err(ktl::errc::oom); }
        m_use.changes = ktl::move(event);
        m_use.next    = s_watched;
        s_watched     = &m_use;
    }
    return Port::bind(port, m_use.changes, key, ABI_ENTITLEMENT_SIGNAL_CHANGED);
}

EntitlementSet::~EntitlementSet() {
    if (!m_use.changes) { return; }
    synchronization::lock_guard guard(g_grant_lock);
    auto** link = &s_watched;
    while (*link != &m_use) { link = &(*link)->next; }
    *link = m_use.next;
}

ktl::result<ktl::ref<EntitlementSet>> EntitlementSet::inherit(const EntitlementSet& sender) {
    auto child = ktl::make_ref<EntitlementSet>();
    if (!child) { return ktl::err(ktl::errc::oom); }
    synchronization::lock_guard guard(g_grant_lock);
    if (!sender.m_sealed) { return ktl::err(ktl::errc::invalid_operation); }
    child->m_ordinary = true;
    for (const auto& branch : sender.m_use.active) {
        if (branch.live() && !child->m_inherited.push_back(branch)) { return ktl::err(ktl::errc::oom); }
    }
    return ktl::result<ktl::ref<EntitlementSet>>::ok(ktl::move(child));
}

ktl::result<void> EntitlementSet::declare(ObjectId issuer, const abi_entitlement_rule& rule, bool activate) {
    if (!valid(rule)) { return ktl::err(ktl::errc::invalid_operation); }
    auto limit = ktl::make_ref<Grant>(issuer, rule, ABI_ENTITLEMENT_CEILING, ktl::ref<Grant>{});
    if (!limit) { return ktl::err(ktl::errc::oom); }
    synchronization::lock_guard guard(g_grant_lock);
    if (m_sealed) { return ktl::err(ktl::errc::invalid_operation); }

    // Build the complete cross product before publishing anything. An exhausted
    // scope or provenance budget must never silently discard a restriction.
    ktl::vector<GrantBranch> additions;
    if (m_ordinary) {
        for (const auto& source : m_inherited) {
            if (source.leaf().entitlement() != limit->entitlement() || !source.live()) { continue; }
            if (!additions.push_back(source)) { return ktl::err(ktl::errc::oom); }
        }
    } else if (!additions.emplace_back()) {
        return ktl::err(ktl::errc::oom);
    }
    if (activate && additions.empty()) { return ktl::err(ktl::errc::rights_violation); }
    for (auto& branch : additions) {
        if (!branch.append(limit)) { return ktl::err(ktl::errc::capacity_exhausted); }
        if (activate && !branch.live()) { return ktl::err(ktl::errc::rights_violation); }
    }
    auto room = reserve(m_ceilings, additions.size());
    if (room.is_err()) { return ktl::err(room.unwrap_err()); }
    if (activate) {
        m_use.prune();
        room = reserve(m_use.active, additions.size());
        if (room.is_err()) { return ktl::err(room.unwrap_err()); }
    }
    for (const auto& branch : additions) {
        (void)m_ceilings.push_back(branch);
        if (activate) { (void)m_use.active.push_back(branch); }
    }
    if (activate) { m_use.changed(); }
    return ktl::result<void>::ok();
}

ktl::result<void> EntitlementSet::seal() {
    synchronization::lock_guard guard(g_grant_lock);
    if (m_sealed) { return ktl::err(ktl::errc::invalid_operation); }
    m_inherited = {};
    m_sealed    = true;
    return ktl::result<void>::ok();
}

ktl::result<void> EntitlementSet::add(const ktl::ref<Grant>& grant) {
    synchronization::lock_guard guard(g_grant_lock);
    m_use.prune();
    for (const auto& branch : m_use.active) {
        if (branch.leaf().id() == grant->id()) { return ktl::err(ktl::errc::already_registered); }
    }
    ktl::vector<GrantBranch> additions;
    for (const auto& limit : m_ceilings) {
        if (limit.leaf().entitlement() != grant->entitlement() || !limit.live()) { continue; }
        GrantBranch branch = limit;
        if (!branch.append(grant)) { return ktl::err(ktl::errc::capacity_exhausted); }
        if (!branch.live()) { return ktl::err(ktl::errc::rights_violation); }
        if (!additions.push_back(ktl::move(branch))) { return ktl::err(ktl::errc::oom); }
    }
    if (additions.empty()) { return ktl::err(ktl::errc::rights_violation); }
    auto room = reserve(m_use.active, additions.size());
    if (room.is_err()) { return ktl::err(room.unwrap_err()); }
    for (auto& branch : additions) { (void)m_use.active.push_back(ktl::move(branch)); }
    m_use.changed();
    return ktl::result<void>::ok();
}

ktl::result<void> EntitlementSet::remove(ObjectId grant_id) {
    synchronization::lock_guard guard(g_grant_lock);
    bool removed = false;
    for (size_t i = m_use.active.size(); i > 0; --i) {
        if (m_use.active[i - 1].leaf().id() != grant_id) { continue; }
        m_use.active.swap_remove(i - 1);
        removed = true;
    }
    if (!removed) { return ktl::err(ktl::errc::invalid_operation); }
    m_use.changed();
    return ktl::result<void>::ok();
}

bool EntitlementSet::inspect(size_t index, abi_entitlement_info& info) const {
    synchronization::lock_guard guard(g_grant_lock);
    for (const auto& branch : m_use.active) {
        if (!branch.live()) { continue; }
        if (index == 0) {
            branch.describe(info);
            return true;
        }
        --index;
    }
    return false;
}

}  // namespace kernel::obj
