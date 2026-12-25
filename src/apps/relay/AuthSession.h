#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

#include "Bytes32.h"

// NIP-42 lets one connection authenticate several pubkeys. The cap keeps
// per-connection memory fixed.
struct AuthedPubkeys {
    static constexpr size_t kMax = 8;

    std::array<Bytes32, kMax> pubkeys{};
    uint8_t count = 0;

    bool empty() const { return count == 0; }
    size_t size() const { return count; }

    std::span<const Bytes32> span() const {
        return std::span<const Bytes32>(pubkeys.data(), count);
    }

    bool contains(std::string_view raw) const {
        if (raw.size() != 32) return false;
        for (uint8_t i = 0; i < count; i++) {
            if (pubkeys[i].sv() == raw) return true;
        }
        return false;
    }

    // true if pk is authenticated afterwards. false if the set is already full.
    bool add(const Bytes32 &pk) {
        if (contains(pk.sv())) return true;
        if (count >= kMax) return false;
        pubkeys[count++] = pk;
        return true;
    }
};

struct AuthSession {

  static constexpr size_t kChallengeSize = 22;

  // NIP-42: created_at should be within about 10 minutes of the current time.
  static constexpr uint64_t kTimeWindowSeconds = 600;

  std::array<char, kChallengeSize> challenge{};
  AuthedPubkeys authed;

  AuthSession(std::string_view token) {
    if (token.size() != kChallengeSize)
      throw herr("challenge size not ", kChallengeSize, " bytes");
    ::memcpy(challenge.data(), token.data(), kChallengeSize);
  }

  bool isAuthed() const { return !authed.empty(); }

  std::string_view challengeSv() const {
    return std::string_view(challenge.data(), challenge.size());
  }
};
