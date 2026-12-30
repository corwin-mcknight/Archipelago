#pragma once

#include <abi/entitlement.h>
#include <kernel/obj/object.h>
#include <kernel/obj/type_registry.h>

#include <ktl/ref>
#include <ktl/result>
#include <ktl/string_view>
#include <ktl/vector>

namespace kernel::obj {

class Event;
class Port;
struct GrantBranch;

class GrantAdmin : public Object {
   public:
    DECLARE_OBJECT_TYPE(GrantAdmin, type_ids::GRANT_ADMIN)
    static constexpr Rights DEFAULT_RIGHTS = RIGHT_READ | RIGHT_WRITE | RIGHT_DUPLICATE;

    GrantAdmin() : Object(TYPE_ID) {}
    static ktl::result<void> register_type(TypeRegistry& registry) {
        return registry.register_type(TYPE_ID, "grant_admin", DEFAULT_RIGHTS);
    }
};

class Grant : public Object {
   public:
    DECLARE_OBJECT_TYPE(Grant, type_ids::GRANT)
    static constexpr Rights DEFAULT_RIGHTS = RIGHT_READ | RIGHT_WRITE | RIGHT_SIGNAL | RIGHT_DUPLICATE;

    static ktl::result<ktl::ref<Grant>> create(ObjectId issuer, const abi_entitlement_rule& rule,
                                               ktl::ref<Grant> parent = {});
    static bool inspect(const ktl::ref<Grant>& grant, abi_entitlement_info& info);
    void revoke();

    static ktl::result<void> register_type(TypeRegistry& registry) {
        return registry.register_type(TYPE_ID, "grant", DEFAULT_RIGHTS);
    }

    // Construction by make_ref only. A grant never owns an issuer, task or handle table.
    Grant(ObjectId issuer, const abi_entitlement_rule& rule, uint32_t kind, ktl::ref<Grant> parent);

   private:
    friend struct GrantBranch;
    friend class EntitlementSet;

    ktl::string_view entitlement() const { return {m_rule.name, m_rule.name_size}; }

    const ObjectId m_issuer;
    const abi_entitlement_rule m_rule;
    const uint32_t m_kind;
    const ktl::ref<Grant> m_parent;
    bool m_revoked = false;
};

// One alternative in the union. Keeping direct references to every source avoids
// retaining ancestor sets and preserves their limits after the original task exits.
struct GrantBranch {
    ktl::ref<Grant> links[ABI_ENTITLEMENT_MAX_SOURCES];
    uint32_t count  = 0;
    uint32_t scopes = 0;

    bool append(const ktl::ref<Grant>& grant);
    bool live() const;
    bool contains(const Grant& grant) const;
    void describe(abi_entitlement_info& info) const;
    const Grant& leaf() const { return *links[count - 1]; }
};

class EntitlementSet : public Object {
   public:
    DECLARE_OBJECT_TYPE(EntitlementSet, type_ids::ENTITLEMENT_SET)
    static constexpr Rights DEFAULT_RIGHTS = RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER | RIGHT_DUPLICATE;

    // A task without a supplied profile gets an immutable empty ceiling.
    explicit EntitlementSet(bool sealed = false) : Object(TYPE_ID), m_sealed(sealed) {}
    ~EntitlementSet() override;
    static ktl::result<ktl::ref<EntitlementSet>> inherit(const EntitlementSet& sender);

    ktl::result<void> declare(ObjectId issuer, const abi_entitlement_rule& rule, bool activate);
    ktl::result<void> seal();
    ktl::result<void> add(const ktl::ref<Grant>& grant);
    ktl::result<void> remove(ObjectId grant_id);
    bool inspect(size_t index, abi_entitlement_info& info) const;
    ktl::result<void> watch(const ktl::ref<Port>& port, uint64_t key);

    static ktl::result<void> register_type(TypeRegistry& registry) {
        return registry.register_type(TYPE_ID, "entitlement_set", DEFAULT_RIGHTS);
    }

   private:
    friend class Grant;

    // Only watched sets participate in revocation fanout. Unlink before dropping
    // these members, so notification never needs a raw pointer to a dying Object.
    struct Membership {
        ktl::vector<GrantBranch> active;
        ktl::ref<Event> changes;
        Membership* next = nullptr;
        void changed() const;
        void prune();
    };
    static Membership* s_watched;

    Membership m_use;
    ktl::vector<GrantBranch> m_ceilings;
    ktl::vector<GrantBranch> m_inherited;
    bool m_ordinary = false;
    bool m_sealed;
};

}  // namespace kernel::obj
