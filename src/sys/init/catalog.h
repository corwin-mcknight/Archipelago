#pragma once
#include <elf/manifest.h>

#include "bootstrap.h"

namespace bootstrap {
// Boot-only index. Manifest strings borrow the initrd until bootstrap_archive returns.
struct Catalog {
    static constexpr size_t LIMIT = MAX_SERVICES + 1;
    struct Program {
        const char* name;
        elf::Manifest manifest;
        bool ready;
    };
    Program programs[LIMIT];
    size_t count;

    enum class Status { MISSING, OFFLINE, READY, DENIED };
    struct Lookup {
        Status status;
        const Program* program;
    };

    const Program* provider(const char* canonical) const {
        for (size_t i = 0; i < count; ++i) {
            if (programs[i].manifest.find(elf::Field::PROVIDER, canonical)) { return &programs[i]; }
        }
        return nullptr;
    }

    Lookup lookup(const elf::Manifest& client, const char* alias) const {
        auto* service = client.find(elf::Field::SERVICE, alias);
        if (!service) { return {Status::DENIED, nullptr}; }
        if (equal(service->value, "com.archipelago.executable.run")) {
            return {Status::READY, nullptr};  // Init itself handles launch requests.
        }
        auto* owner = provider(service->value);
        if (!owner) { return {Status::MISSING, nullptr}; }
        return {owner->ready ? Status::READY : Status::OFFLINE, owner};
    }

    const char* validate(const Configuration& config) const {
        for (size_t i = 0; i < count; ++i) {
            for (const auto& d : programs[i].manifest) {
                if (d.field == elf::Field::PROVIDER &&
                    (equal(d.key, "com.archipelago.executable.run") || provider(d.key) != &programs[i])) {
                    return "ambiguous provider";
                }
            }
        }
        // Diagnose cycles before phase order. Optional edges never block startup.
        uint32_t visiting = 0, done = 0;
        for (size_t i = 0; i < count; ++i) {
            if (!config.find(programs[i].name)) { continue; }
            if (auto* error = visit(i, visiting, done)) { return error; }
        }
        for (size_t i = 0; i < count; ++i) {
            const auto& program = programs[i];
            auto* member        = config.find(program.name);
            if (!member) { continue; }
            auto* activation = program.manifest.find(elf::Field::ACTIVATION, "activation");
            if (activation && (!member->phase || !equal(activation->value, "boot"))) {
                return "activation conflicts with boot configuration";
            }
            for (const auto& d : program.manifest) {
                if (!required(d)) { continue; }
                auto* dependency = config.find(provider(d.value)->name);
                if (!dependency || !dependency->phase || (member->phase && dependency->phase >= member->phase)) {
                    return "required provider not scheduled earlier";
                }
            }
        }
        return nullptr;
    }

   private:
    static bool required(const elf::Declaration& d) {
        return d.field == elf::Field::SERVICE && !(d.flags & elf::Declaration::OPTIONAL) &&
               !equal(d.value, "com.archipelago.executable.run");
    }
    const char* visit(size_t i, uint32_t& visiting, uint32_t& done) const {
        static_assert(LIMIT <= 32);
        const uint32_t bit = 1u << i;
        if (done & bit) { return nullptr; }
        if (visiting & bit) { return "provider dependency cycle"; }
        visiting |= bit;
        for (const auto& d : programs[i].manifest) {
            if (!required(d)) { continue; }
            auto* owner = provider(d.value);
            if (!owner) { return "missing required provider"; }
            if (auto* error = visit(static_cast<size_t>(owner - programs), visiting, done)) { return error; }
        }
        visiting &= ~bit;
        done |= bit;
        return nullptr;
    }
};
}  // namespace bootstrap
