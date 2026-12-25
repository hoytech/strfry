#pragma once
#include "golpe.h"
#include "ReadRestrictor.h"
#include "PackedEvent.h"

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

std::atomic<ConfigValues*> currentCfg;

namespace {

void expect(bool cond, std::string_view label) {
    if (!cond) {
        std::cerr << "FAILED: " << label << "\n";
        std::exit(EXIT_FAILURE);
    }
}

Bytes32 fromHexPub(std::string_view hex) {
    return Bytes32(from_hex(std::string(hex), false));
}

std::string makePackedEvent(uint64_t kind, const Bytes32 &author, const Bytes32 *recipient) {
    PackedEventTagBuilder tags;
    if (recipient) tags.add('p', recipient->sv());

    PackedEventBuilder ev(
        std::string(32, '\x11'),
        author.sv(),
        1,
        kind,
        0,
        tags
    );

    return ev.buf;
}

} // namespace

int main() {
    constexpr std::string_view PUB_A_HEX = "003ba9b2c5bd8afeed41a4ce362a8b7fc3ab59c25b6a1359cae9093f296dac01";
    constexpr std::string_view PUB_B_HEX = "cc49e2a58373abc226eee84bee9ba954615aa2ef1563c4f955a74c4606a3b1fa";
    constexpr std::string_view PUB_C_HEX = "e83f7c58291be6a4d05c13f78a2e94b61d37c085f4a2960db51c8ef73a41d9f2";

    ConfigValues cfg1(1);
    cfg1.relay__auth__restrictedReadKinds = "4, 1059";
    cfg1.relay__auth__restrictReadToInvolvedPubkey = true;
    currentCfg.store(&cfg1);

    {
        auto &kinds = ReadRestrictor::restrictedKinds();
        expect(kinds.contains(4), "restricted kinds includes 4");
        expect(kinds.contains(1059), "restricted kinds includes 1059");
    }

    ConfigValues cfg2(2);
    cfg2.relay__auth__restrictedReadKinds = "1059";
    cfg2.relay__auth__restrictReadToInvolvedPubkey = true;
    currentCfg.store(&cfg2);

    {
        auto &kinds = ReadRestrictor::restrictedKinds();
        expect(!kinds.contains(4), "restricted kinds reloaded without 4");
        expect(kinds.contains(1059), "restricted kinds reloaded with 1059");
    }

    ConfigValues cfg3(3);
    cfg3.relay__auth__restrictedReadKinds = "4, 1059";
    cfg3.relay__auth__restrictReadToInvolvedPubkey = true;
    currentCfg.store(&cfg3);

    const Bytes32 pubA = fromHexPub(PUB_A_HEX);
    const Bytes32 pubB = fromHexPub(PUB_B_HEX);
    const Bytes32 pubC = fromHexPub(PUB_C_HEX);

    {
        NostrFilter restrictedFilter(tao::json::from_string(R"({"kinds":[4,1059]})"), cfg().relay__maxFilterLimit);
        NostrFilter mixedFilter(tao::json::from_string(R"({"kinds":[1,4]})"), cfg().relay__maxFilterLimit);
        NostrFilter noKindsFilter(tao::json::from_string(R"({"authors":["003ba9b2c5bd8afeed41a4ce362a8b7fc3ab59c25b6a1359cae9093f296dac01"]})"), cfg().relay__maxFilterLimit);

        expect(ReadRestrictor::isFilterFullyRestricted(restrictedFilter), "fully restricted filter");
        expect(!ReadRestrictor::isFilterFullyRestricted(mixedFilter), "mixed filter not fully restricted");
        expect(!ReadRestrictor::isFilterFullyRestricted(noKindsFilter), "filter without kinds not fully restricted");
    }

    {
        NostrFilterGroup allRestricted(tao::json::from_string(R"([{"kinds":[4]},{"kinds":[1059]}])"));
        NostrFilterGroup mixed(tao::json::from_string(R"([{"kinds":[4]},{"kinds":[1]}])"));
        NostrFilterGroup empty;

        expect(ReadRestrictor::isFilterGroupFullyRestricted(allRestricted), "all filters restricted");
        expect(!ReadRestrictor::isFilterGroupFullyRestricted(mixed), "filter group with unrestricted kind");
        expect(!ReadRestrictor::isFilterGroupFullyRestricted(empty), "empty filter group not restricted");
    }

    {
        auto pubAHex = std::string(PUB_A_HEX);
        FilterSetBytes set(tao::json::from_string("[\"" + pubAHex + "\",\"" + pubAHex + "\"]"), true, 32, 32);
        FilterSetBytes mixedSet(tao::json::from_string("[\"" + pubAHex + "\",\"" + std::string(PUB_B_HEX) + "\"]"), true, 32, 32);
        FilterSetBytes emptySet(tao::json::from_string("[]"), true, 32, 32);

        expect(ReadRestrictor::allPubkeysMatch(set, pubA), "all pubkeys match authed key");
        expect(!ReadRestrictor::allPubkeysMatch(mixedSet, pubA), "mixed pubkeys do not match");
        expect(!ReadRestrictor::allPubkeysMatch(emptySet, pubA), "empty pubkey set does not match");
    }

    {
        NostrFilterGroup restricted(tao::json::from_string(R"({"kinds":[4]})"));
        NostrFilterGroup unrestricted(tao::json::from_string(R"({"kinds":[1]})"));
        NostrFilterGroup authorScoped(tao::json::from_string(
            R"({"kinds":[4],"authors":["003ba9b2c5bd8afeed41a4ce362a8b7fc3ab59c25b6a1359cae9093f296dac01"]})"));
        NostrFilterGroup pScoped(tao::json::from_string(
            R"({"kinds":[4],"#p":["003ba9b2c5bd8afeed41a4ce362a8b7fc3ab59c25b6a1359cae9093f296dac01"]})"));
        NostrFilterGroup wrongScope(tao::json::from_string(
            R"({"kinds":[4],"authors":["cc49e2a58373abc226eee84bee9ba954615aa2ef1563c4f955a74c4606a3b1fa"]})"));
        NostrFilterGroup noKinds(tao::json::from_string(
            R"({"authors":["003ba9b2c5bd8afeed41a4ce362a8b7fc3ab59c25b6a1359cae9093f296dac01"]})"));

        expect(!ReadRestrictor::isFilterAllowedToCount(restricted, Bytes32()), "COUNT restricted requires auth");
        expect(ReadRestrictor::isFilterAllowedToCount(unrestricted, Bytes32()), "COUNT unrestricted allowed");
        expect(ReadRestrictor::isFilterAllowedToCount(authorScoped, pubA), "COUNT author-scoped allowed");
        expect(ReadRestrictor::isFilterAllowedToCount(pScoped, pubA), "COUNT p-scoped allowed");
        expect(!ReadRestrictor::isFilterAllowedToCount(wrongScope, pubA), "COUNT wrong scope blocked");
        expect(ReadRestrictor::isFilterAllowedToCount(noKinds, Bytes32()), "COUNT filter without kinds allowed");
    }

    {
        std::string unrestrictedPacked = makePackedEvent(1, pubA, nullptr);
        std::string restrictedToB = makePackedEvent(4, pubA, &pubB);

        expect(ReadRestrictor::shouldSendToSubscriber(PackedEventView(unrestrictedPacked), Bytes32()), "unrestricted event visible");
        expect(!ReadRestrictor::shouldSendToSubscriber(PackedEventView(restrictedToB), Bytes32()), "restricted event hidden without auth");
        expect(ReadRestrictor::shouldSendToSubscriber(PackedEventView(restrictedToB), pubB), "restricted event visible to recipient");
        expect(ReadRestrictor::shouldSendToSubscriber(PackedEventView(restrictedToB), pubA), "restricted event visible to author");
        expect(!ReadRestrictor::shouldSendToSubscriber(PackedEventView(restrictedToB), pubC), "restricted event hidden from unrelated pubkey");
    }

    ConfigValues cfg4(4);
    cfg4.relay__auth__restrictedReadKinds = "4, 1059";
    cfg4.relay__auth__restrictReadToInvolvedPubkey = false;
    currentCfg.store(&cfg4);

    {
        std::string restrictedToB = makePackedEvent(4, pubB, nullptr);
        expect(ReadRestrictor::shouldSendToSubscriber(PackedEventView(restrictedToB), pubA),
               "restricted event visible when involved-pubkey restriction disabled");
    }

    std::cout << "ReadRestrictor tests passed\n";
    return EXIT_SUCCESS;
}
