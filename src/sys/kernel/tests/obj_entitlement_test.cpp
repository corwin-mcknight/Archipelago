#include <kernel/obj/entitlement.h>
#include <kernel/obj/port.h>
#include <kernel/sched/task.h>
#include <kernel/testing/testing.h>

using namespace kernel::obj;
using kernel::sched::Task;

KTEST_MODULE_WITH_INIT("obj/entitlement", init_objects);

static void init_objects() { obj_init(); }

namespace {

static_assert(sizeof(abi_entitlement_info) <= 2048);
static_assert(sizeof(abi_entitlement_scope::bytes) == 256);

abi_entitlement_rule rule(ktl::string_view name, ktl::string_view scope = {}) {
    abi_entitlement_rule out{};
    out.name_size = static_cast<uint32_t>(name.copy(out.name, sizeof(out.name)));
    if (!scope.empty()) {
        out.scope_count    = 1;
        out.scopes[0].size = static_cast<uint32_t>(scope.copy(out.scopes[0].bytes, sizeof(out.scopes[0].bytes)));
    }
    return out;
}

// A test service whose opaque clauses each mean exact byte equality.
bool allows(const EntitlementSet& set, ktl::string_view name, ktl::string_view resource) {
    abi_entitlement_info info;
    for (size_t i = 0; set.inspect(i, info); ++i) {
        if (ktl::string_view(info.name, info.name_size) != name) { continue; }
        bool all = true;
        for (uint32_t j = 0; j < info.scope_count; ++j) {
            if (ktl::string_view(info.scopes[j].bytes, info.scopes[j].size) != resource) { all = false; }
        }
        if (all) { return true; }
    }
    return false;
}

}  // namespace

KTEST_CASE(entitlement_intersects_every_source_and_unions_alternatives) {
    EntitlementSet set;
    KTEST_REQUIRE(set.declare(10, rule("read", "/notes"), false));
    KTEST_REQUIRE(set.declare(10, rule("read", "/draft"), false));
    KTEST_REQUIRE(set.seal());
    KTEST_EXPECT_FALSE(allows(set, "read", "/notes"));
    KTEST_EXPECT_ERR(set.declare(10, rule("read"), true), ktl::errc::invalid_operation);
    KTEST_EXPECT_ERR(set.seal(), ktl::errc::invalid_operation);

    KTEST_UNWRAP(root, Grant::create(11, rule("read", "/notes")));
    KTEST_UNWRAP(narrowed, Grant::create(12, rule("read", "/notes"), root));
    KTEST_UNWRAP(other, Grant::create(13, rule("write")));
    KTEST_EXPECT_ERR(set.add(other), ktl::errc::rights_violation);
    KTEST_EXPECT_ERR(Grant::create(12, rule("write"), root), ktl::errc::rights_violation);
    KTEST_REQUIRE(set.add(narrowed));
    KTEST_EXPECT_ERR(set.add(narrowed), ktl::errc::already_registered);
    KTEST_EXPECT_TRUE(allows(set, "read", "/notes"));
    KTEST_EXPECT_FALSE(allows(set, "read", "/draft"));
    KTEST_EXPECT_FALSE(allows(set, "write", "/notes"));
    abi_entitlement_info info;
    KTEST_REQUIRE(set.inspect(0, info));
    KTEST_EXPECT_ALL(info.source_count == 3, info.scope_count == 3, info.sources[0].kind == ABI_ENTITLEMENT_CEILING,
                     info.sources[1].grant_id == root->id(), info.sources[1].issuer_id == 11,
                     info.sources[2].kind == ABI_ENTITLEMENT_DERIVED, info.grant_id == narrowed->id());
    KTEST_UNWRAP(broad, Grant::create(14, rule("read")));
    KTEST_REQUIRE(set.add(broad));
    KTEST_EXPECT_TRUE(allows(set, "read", "/draft"));
    KTEST_EXPECT_FALSE(allows(set, "read", "/private"));
    root->revoke();
    KTEST_EXPECT_TRUE(allows(set, "read", "/notes"));
    KTEST_EXPECT_FALSE(Grant::inspect(narrowed, info));
    KTEST_EXPECT_ERR(Grant::create(12, rule("read"), root), ktl::errc::rights_violation);
    KTEST_REQUIRE(set.remove(broad->id()));
    KTEST_EXPECT_FALSE(allows(set, "read", "/notes"));
    KTEST_EXPECT_ERR(set.add(narrowed), ktl::errc::rights_violation);
    KTEST_EXPECT_ERR(set.remove(broad->id()), ktl::errc::invalid_operation);
}

KTEST_CASE(entitlement_ordinary_launch_retains_revocable_provenance_after_exit) {
    KTEST_UNWRAP(root, Grant::create(8, rule("read", "/notes")));
    KTEST_UNWRAP(sibling, Grant::create(9, rule("read", "/draft")));
    ktl::ref<EntitlementSet> child;
    {
        auto profile = ktl::make_ref<EntitlementSet>();
        KTEST_REQUIRE(profile->declare(1, rule("read"), false));
        KTEST_REQUIRE(profile->add(root));
        KTEST_REQUIRE(profile->add(sibling));
        KTEST_EXPECT_ERR(EntitlementSet::inherit(*profile), ktl::errc::invalid_operation);
        KTEST_REQUIRE(profile->seal());
        auto caller = ktl::make_ref<Task>(profile);
        KTEST_UNWRAP(inherited, EntitlementSet::inherit(*caller->entitlements()));
        child = ktl::move(inherited);
        KTEST_EXPECT_ERR(child->declare(2, rule("run.independent"), true), ktl::errc::rights_violation);
        KTEST_REQUIRE(child->declare(2, rule("read", "/notes"), true));
        KTEST_REQUIRE(child->seal());
        KTEST_REQUIRE(profile->remove(root->id()));
        KTEST_EXPECT_FALSE(allows(*profile, "read", "/notes"));
        KTEST_EXPECT_TRUE(allows(*child, "read", "/notes"));
        KTEST_EXPECT_FALSE(allows(*child, "read", "/draft"));
        KTEST_EXPECT_EQUAL(caller.ref_count(), 1u);
    }
    KTEST_EXPECT_TRUE(allows(*child, "read", "/notes"));
    KTEST_UNWRAP(replacement, Grant::create(3, rule("read")));
    KTEST_REQUIRE(child->add(replacement));
    KTEST_EXPECT_FALSE(allows(*child, "read", "/draft"));
    root->revoke();
    KTEST_EXPECT_FALSE(allows(*child, "read", "/notes"));
    KTEST_EXPECT_FALSE(allows(*child, "read", "/draft"));
    KTEST_UNWRAP(regrant, Grant::create(3, rule("read", "/notes")));
    KTEST_REQUIRE(child->add(regrant));
    KTEST_EXPECT_FALSE(allows(*child, "read", "/notes"));
    sibling->revoke();
    KTEST_UNWRAP(late, Grant::create(4, rule("read")));
    KTEST_EXPECT_ERR(child->add(late), ktl::errc::rights_violation);
    abi_entitlement_info info;
    KTEST_EXPECT_FALSE(child->inspect(0, info));
}

KTEST_CASE(entitlement_sibling_survival_and_regrant_require_new_lineage) {
    EntitlementSet set;
    KTEST_REQUIRE(set.declare(1, rule("camera"), false));
    KTEST_REQUIRE(set.seal());
    KTEST_UNWRAP(source, Grant::create(2, rule("camera")));
    KTEST_UNWRAP(left, Grant::create(3, rule("camera", "left"), source));
    KTEST_UNWRAP(right, Grant::create(3, rule("camera", "right"), source));
    KTEST_REQUIRE(set.add(left));
    KTEST_REQUIRE(set.add(right));
    KTEST_UNWRAP(child, EntitlementSet::inherit(set));
    KTEST_REQUIRE(child->declare(3, rule("camera"), true));
    left->revoke();
    KTEST_EXPECT_FALSE(allows(*child, "camera", "left"));
    KTEST_EXPECT_TRUE(allows(*child, "camera", "right"));
    source->revoke();
    source->revoke();
    KTEST_EXPECT_FALSE(allows(*child, "camera", "right"));
    KTEST_UNWRAP(fresh, Grant::create(2, rule("camera")));
    KTEST_REQUIRE(set.add(fresh));
    KTEST_EXPECT_TRUE(allows(set, "camera", "left"));
    KTEST_EXPECT_FALSE(allows(*child, "camera", "left"));
    KTEST_EXPECT_ERR(child->add(fresh), ktl::errc::rights_violation);
}

KTEST_CASE(entitlement_empty_invalid_and_opaque_scopes_are_distinct) {
    auto empty        = rule("read");
    empty.scope_count = 1;
    EntitlementSet denied;
    KTEST_EXPECT_ERR(denied.declare(1, empty, true), ktl::errc::rights_violation);
    KTEST_REQUIRE(denied.declare(1, empty, false));
    KTEST_UNWRAP(grant, Grant::create(1, rule("read")));
    KTEST_EXPECT_ERR(denied.add(grant), ktl::errc::rights_violation);
    KTEST_EXPECT_ERR(Grant::create(1, {}), ktl::errc::invalid_operation);
    empty.name_size = ABI_ENTITLEMENT_NAME_BYTES + 1;
    KTEST_EXPECT_ERR(denied.declare(1, empty, false), ktl::errc::invalid_operation);
    empty             = rule("read");
    empty.scope_count = ABI_ENTITLEMENT_RULE_SCOPES + 1;
    KTEST_EXPECT_ERR(Grant::create(1, empty), ktl::errc::invalid_operation);
    empty.scope_count    = 1;
    empty.scopes[0].size = ABI_ENTITLEMENT_SCOPE_BYTES + 1;
    KTEST_EXPECT_ERR(Grant::create(1, empty), ktl::errc::invalid_operation);

    auto opaque           = rule("read");
    opaque.name[5]        = 'x';
    opaque.scope_count    = 1;
    opaque.scopes[0].size = ABI_ENTITLEMENT_SCOPE_BYTES;
    for (uint32_t i = 0; i < ABI_ENTITLEMENT_SCOPE_BYTES; ++i) { opaque.scopes[0].bytes[i] = static_cast<char>(i); }
    opaque.scopes[0].bytes[0] = '/';
    opaque.scopes[1].bytes[0] = 'x';
    EntitlementSet set;
    KTEST_REQUIRE(set.declare(1, opaque, true));
    KTEST_EXPECT_TRUE(allows(set, "read", {opaque.scopes[0].bytes, ABI_ENTITLEMENT_SCOPE_BYTES}));
    abi_entitlement_info info;
    KTEST_REQUIRE(set.inspect(0, info));
    KTEST_EXPECT_ALL(info.name[5] == 0, info.scopes[1].bytes[0] == 0, info.reserved == 0);
}

KTEST_CASE(entitlement_limits_fail_atomically) {
    auto many        = rule("read", "a");
    many.scope_count = ABI_ENTITLEMENT_RULE_SCOPES;
    for (uint32_t i = 1; i < many.scope_count; ++i) { many.scopes[i] = many.scopes[0]; }
    EntitlementSet set;
    KTEST_REQUIRE(set.declare(1, rule("read"), false));
    KTEST_REQUIRE(set.declare(1, many, false));
    KTEST_UNWRAP(root, Grant::create(2, many));
    KTEST_EXPECT_ERR(set.add(root), ktl::errc::capacity_exhausted);
    KTEST_EXPECT_ERR(Grant::create(3, many, root), ktl::errc::capacity_exhausted);
    abi_entitlement_info info;
    KTEST_EXPECT_FALSE(set.inspect(0, info));
    for (uint32_t i = 1; i < ABI_ENTITLEMENT_MAX_SOURCES; ++i) {
        KTEST_UNWRAP(next, Grant::create(2, rule("read"), root));
        root = ktl::move(next);
    }
    KTEST_EXPECT_ERR(Grant::create(2, rule("read"), root), ktl::errc::capacity_exhausted);
    KTEST_REQUIRE(Grant::inspect(root, info));
    KTEST_EXPECT_EQUAL(info.source_count, ABI_ENTITLEMENT_MAX_SOURCES);
    EntitlementSet lots;
    for (uint32_t i = 0; i < ABI_ENTITLEMENT_MAX_BRANCHES; ++i) { KTEST_REQUIRE(lots.declare(1, rule("read"), true)); }
    KTEST_EXPECT_ERR(lots.declare(1, rule("read"), true), ktl::errc::capacity_exhausted);
    KTEST_REQUIRE(lots.seal());
    KTEST_UNWRAP(child, EntitlementSet::inherit(lots));
    KTEST_REQUIRE(child->declare(1, rule("read", "/notes"), true));
    KTEST_EXPECT_ERR(child->declare(1, rule("read"), true), ktl::errc::capacity_exhausted);
    KTEST_EXPECT_TRUE(child->inspect(ABI_ENTITLEMENT_MAX_BRANCHES - 1, info));
    KTEST_EXPECT_FALSE(child->inspect(ABI_ENTITLEMENT_MAX_BRANCHES, info));
    KTEST_EXPECT_FALSE(allows(*child, "read", "/private"));
}

KTEST_CASE(entitlement_subscribers_coalesce_and_recover_independently) {
    auto slow = ktl::make_ref<Port>(), fast = ktl::make_ref<Port>();
    EntitlementSet set;
    KTEST_REQUIRE(set.declare(1, rule("camera"), false));
    KTEST_REQUIRE(set.seal());
    KTEST_REQUIRE(set.watch(slow, 41));
    KTEST_REQUIRE(set.watch(fast, 42));
    Port::Packet packet;
    KTEST_EXPECT_FALSE(slow->dequeue(packet));
    for (uint32_t i = 0; i < 128; ++i) {
        KTEST_UNWRAP(source, Grant::create(2, rule("camera")));
        KTEST_REQUIRE(set.add(source));
        KTEST_REQUIRE(fast->dequeue(packet));
        KTEST_EXPECT_ALL(packet.key == 42, packet.signals == ABI_ENTITLEMENT_SIGNAL_CHANGED);
        source->revoke();
        KTEST_REQUIRE(fast->dequeue(packet));
        KTEST_EXPECT_FALSE(fast->dequeue(packet));
    }
    KTEST_REQUIRE(slow->dequeue(packet));
    KTEST_EXPECT_ALL(packet.key == 41, packet.signals == ABI_ENTITLEMENT_SIGNAL_CHANGED);
    KTEST_EXPECT_FALSE(slow->dequeue(packet));
    KTEST_EXPECT_FALSE(allows(set, "camera", "frame"));
    KTEST_UNWRAP(again, Grant::create(2, rule("camera")));
    KTEST_REQUIRE(set.add(again));
    KTEST_EXPECT_TRUE(slow->dequeue(packet));
    KTEST_EXPECT_EQUAL(fast->unbind(42), 1u);
    KTEST_REQUIRE(set.remove(again->id()));
    KTEST_EXPECT_TRUE(slow->dequeue(packet));
    KTEST_EXPECT_FALSE(fast->dequeue(packet));
}
