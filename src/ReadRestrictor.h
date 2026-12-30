#pragma once

#include <span>
#include <string_view>

#include "PackedEvent.h"
#include "config.h"
#include "filters.h"

#include "golpe.h"

struct ReadRestrictor {
private:
    inline static uint64_t configVer = 0;
    inline static flat_hash_set<uint64_t> restrictedKinds_;

public:
    static void init(){
        parseCommaSeparatedKinds(cfg().relay__auth__restrictedReadKinds, restrictedKinds_);
    }

    static flat_hash_set<uint64_t>& restrictedKinds() {
        if (configVer != cfg().version()) {
            init();
            configVer = cfg().version();
        }
        return restrictedKinds_;
    }

    static bool isFilterGroupFullyRestricted(const NostrFilterGroup &fg) {
        if (restrictedKinds().empty() || fg.filters.empty()) return false;
        for (const auto& f : fg.filters) {
            if (!isFilterFullyRestricted(f)) return false;
        }
        return true;
    }

    static bool isFilterFullyRestricted(const NostrFilter &filter) {
        if (!filter.kinds) return false;

        for (size_t i = 0; i < filter.kinds->size(); ++i) {
            uint64_t kind = filter.kinds->at(i);

            if (!restrictedKinds().contains(kind)) {
                return false;
            }
        }
        return true;
    }

    static bool containsPubkey(std::span<const Bytes32> pubkeys, std::string_view raw) {
        for (const auto &pk : pubkeys) {
            if (pk.sv() == raw) return true;
        }
        return false;
    }

    // Every pubkey named by the filter is one this connection authenticated.
    static bool allPubkeysAuthed(const FilterSetBytes &set, std::span<const Bytes32> authed) {
        if (set.size() == 0 || authed.empty()) return false;

        for (size_t i = 0; i < set.size(); ++i) {
            if (!containsPubkey(authed, set.at(i))) return false;
        }
        return true;
    }

    static bool isFilterAllowedToCount(const NostrFilterGroup &fg, std::span<const Bytes32> pubkeys) {
        if (restrictedKinds().empty()) return true;

        for (const auto &f: fg.filters) {
            if (!f.kinds) continue;
            bool hasSomeRestrictedKind = false;
            for (size_t i = 0; i < f.kinds->size(); ++i) {
                uint64_t kind = f.kinds->at(i);
                if (restrictedKinds().contains(kind)) {
                    hasSomeRestrictedKind = true;
                    break;
                }
            }
            if (hasSomeRestrictedKind) {
                if (pubkeys.empty()) {
                    return false;
                }
                if (!cfg().relay__auth__restrictReadToInvolvedPubkey) {
                    continue;
                }
                bool authorScoped = f.authors && allPubkeysAuthed(*f.authors, pubkeys);
                bool pScoped = false;
                if (auto it = f.tags.find('p'); it != f.tags.end()) {
                    pScoped = allPubkeysAuthed(it->second, pubkeys);
                }
                if (!authorScoped && !pScoped) return false;
            }
        }
        return true;
    }

    // Returns true if the event should be sent to the subscriber
    static bool shouldSendToSubscriber(const PackedEventView &packed, std::span<const Bytes32> subscriberAuthedPubkeys) {
        if (!restrictedKinds().contains(packed.kind())) {
            return true;
        }

        if (subscriberAuthedPubkeys.empty()) {
            return false;
        }

        if(!cfg().relay__auth__restrictReadToInvolvedPubkey) return true;

        if (containsPubkey(subscriberAuthedPubkeys, packed.pubkey())) return true;

        bool involved = false;

        packed.foreachTag([&](char tagName, std::string_view tagVal) {
            if (tagName == 'p' && tagVal.size() == 32 && containsPubkey(subscriberAuthedPubkeys, tagVal)) {
                involved = true;
                return false;
            }

            return true;
        });

        return involved;
    }
};
