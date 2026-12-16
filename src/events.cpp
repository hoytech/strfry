#include <negentropy.h>

#include "events.h"
#include "jsonParseUtils.h"


std::string nostrJsonToPackedEvent(const tao::json::value &v) {
    PackedEventTagBuilder tagBuilder;

    // Extract values from JSON, add strings to builder

    auto id = from_hex(jsonGetString(v.at("id"), "event id field was not a string"), false);
    auto pubkey = from_hex(jsonGetString(v.at("pubkey"), "event pubkey field was not a string"), false);
    uint64_t created_at = jsonGetUnsigned(v.at("created_at"), "event created_at field was not an integer");
    uint64_t kind = jsonGetUnsigned(v.at("kind"), "event kind field was not an integer");

    if (id.size() != 32) throw herr("unexpected id size");
    if (pubkey.size() != 32) throw herr("unexpected pubkey size");

    jsonGetString(v.at("content"), "event content field was not a string");

    uint64_t expiration = 0;

    if (isReplaceableKind(kind)) {
        // Prepend virtual d-tag. Any later d-tags will be ignored during indexing
        tagBuilder.add('d', "");
    }

    if (jsonGetArray(v.at("tags"), "tags field not an array").size() > cfg().events__maxNumTags) throw herr("too many tags: ", v.at("tags").get_array().size());
    for (auto &tagArr : v.at("tags").get_array()) {
        auto &tag = jsonGetArray(tagArr, "tag in tags field was not an array");
        if (tag.size() < 1) throw herr("too few fields in tag");

        auto tagName = jsonGetString(tag.at(0), "tag name was not a string");
        auto tagVal = tag.size() >= 2 ? jsonGetString(tag.at(1), "tag val was not a string") : "";

        if (tagName.size() == 1) {
            if (tagVal.size() > cfg().events__maxTagValSize) throw herr("tag val too large: ", tagVal.size());

            if (tagName == "e" || tagName == "p") {
                if (tagVal.size() != 64) throw herr("unexpected size for fixed-size tag: ", tagName);
                tagVal = from_hex(tagVal, false);
            } else if (tagName == "a" && kind == 5) {
                auto [tagKind, tagPubkey, tagDTag] = parseATag(tagVal);
                if (tagPubkey != pubkey) throw herr("can't delete other user's events");
            }

            if (tagVal.size() <= MAX_INDEXED_TAG_VAL_SIZE) {
                tagBuilder.add(tagName[0], tagVal);
            }
        } else if (tagName == "expiration") {
            if (expiration == 0) {
                expiration = parseUint64(tagVal);
                if (expiration < 100) throw herr("invalid expiration");
            }
        }
    }

    if (isParamReplaceableKind(kind)) {
        // Append virtual d-tag. Will be overidden by any previous d-tags.
        tagBuilder.add('d', "");
    }

    if (isEphemeralKind(kind)) {
        expiration = 1;
    }

    PackedEventBuilder builder(id, pubkey, created_at, kind, expiration, tagBuilder);

    return std::move(builder.buf);
}

Bytes32 nostrHash(const tao::json::value &origJson) {
    tao::json::value arr = tao::json::empty_array;

    arr.emplace_back(0);

    arr.emplace_back(origJson.at("pubkey"));
    arr.emplace_back(origJson.at("created_at"));
    arr.emplace_back(origJson.at("kind"));
    arr.emplace_back(origJson.at("tags"));
    arr.emplace_back(origJson.at("content"));

    std::string encoded = tao::json::to_string(arr);

    return sha256(encoded);
}

bool verifySig(secp256k1_context* ctx, std::string_view sig, std::string_view hash, std::string_view pubkey) {
    if (sig.size() != 64 || hash.size() != 32 || pubkey.size() != 32) throw herr("verify sig: bad input size");

    secp256k1_xonly_pubkey pubkeyParsed;
    if (!secp256k1_xonly_pubkey_parse(ctx, &pubkeyParsed, (const uint8_t*)pubkey.data())) throw herr("verify sig: bad pubkey");

    return secp256k1_schnorrsig_verify(
                ctx,
                (const uint8_t*)sig.data(),
                (const uint8_t*)hash.data(),
#ifdef SECP256K1_SCHNORRSIG_EXTRAPARAMS_INIT // old versions of libsecp256k1 didn't take a msg size param, this define added just after
                hash.size(),
#endif
                &pubkeyParsed
    );
}

void verifyNostrEvent(secp256k1_context *secpCtx, PackedEventView packed, const tao::json::value &origJson) {
    auto hash = nostrHash(origJson);
    if (hash != Bytes32(packed.id())) throw herr("bad event id");

    bool valid = verifySig(secpCtx, from_hex(jsonGetString(origJson.at("sig"), "event sig was not a string"), false), packed.id(), packed.pubkey());
    if (!valid) throw herr("bad signature");
}

void verifyNostrEventJsonSize(std::string_view jsonStr) {
    if (jsonStr.size() > cfg().events__maxEventSize) throw herr("event too large: ", jsonStr.size());
}

void verifyEventTimestamp(PackedEventView packed) {
    auto now = hoytech::curr_time_s();
    auto ts = packed.created_at();

    bool isEphemeral = packed.expiration() == 1;

    uint64_t earliest = now - (isEphemeral ? cfg().events__rejectEphemeralEventsOlderThanSeconds : cfg().events__rejectEventsOlderThanSeconds);
    uint64_t latest = now + cfg().events__rejectEventsNewerThanSeconds;

    // overflows
    if (earliest > now) earliest = 0;
    if (latest < now) latest = MAX_U64 - 1;

    if (ts < earliest) throw herr(isEphemeral ? "ephemeral event expired" : "created_at too early");
    if (ts > latest) throw herr("created_at too late");

    if (packed.expiration() > 1 && packed.expiration() <= now) throw herr("event expired");
}


void parseAndVerifyEvent(const tao::json::value &origJson, secp256k1_context *secpCtx, bool verifyMsg, bool verifyTime, std::string &packedStr, std::string &jsonStr) {
    if (!origJson.is_object()) throw herr("event is not an object");

    packedStr = nostrJsonToPackedEvent(origJson);
    PackedEventView packed(packedStr);
    if (verifyTime) verifyEventTimestamp(packed);
    if (verifyMsg) verifyNostrEvent(secpCtx, packed, origJson);

    // Build new object to remove unknown top-level fields from json
    jsonStr = tao::json::to_string(tao::json::value({
        { "content", &origJson.at("content") },
        { "created_at", &origJson.at("created_at") },
        { "id", &origJson.at("id") },
        { "kind", &origJson.at("kind") },
        { "pubkey", &origJson.at("pubkey") },
        { "sig", &origJson.at("sig") },
        { "tags", &origJson.at("tags") },
    }));

    if (verifyMsg) verifyNostrEventJsonSize(jsonStr);
}






std::optional<defaultDb::environment::View_Event> lookupEventById(lmdb::txn &txn, std::string_view id) {
    std::optional<defaultDb::environment::View_Event> output;

    env.generic_foreachFull(txn, env.dbi_Event__id, makeKey_StringUint64(id, 0), lmdb::to_sv<uint64_t>(0), [&](auto k, auto v) {
        if (k.starts_with(id)) output = env.lookup_Event(txn, lmdb::from_sv<uint64_t>(v));
        return false;
    });

    return output;
}

defaultDb::environment::View_Event lookupEventByLevId(lmdb::txn &txn, uint64_t levId) {
    auto view = env.lookup_Event(txn, levId);
    if (!view) throw herr("unable to lookup event by levId");
    return *view;
}

uint64_t getMostRecentLevId(lmdb::txn &txn) {
    uint64_t levId = 0;

    env.foreach_Event(txn, [&](auto &ev){
        levId = ev.primaryKeyId;
        return false;
    }, true);

    return levId;
}


// Return result validity same as getEventJson(), see below

std::string_view decodeEventPayload(lmdb::txn &txn, Decompressor &decomp, std::string_view raw, uint32_t *outDictId, size_t *outCompressedSize) {
    if (raw.size() == 0) throw herr("empty event in EventPayload");

    if (raw[0] == '\x00') {
        if (outDictId) *outDictId = 0;
        return raw.substr(1);
    } else if (raw[0] == '\x01') {
        raw = raw.substr(1);
        if (raw.size() < 4) throw herr("EventPayload record too short to read dictId");
        uint32_t dictId = lmdb::from_sv<uint32_t>(raw.substr(0, 4));
        raw = raw.substr(4);

        decomp.reserve(cfg().events__maxEventSize);
        std::string_view buf = decomp.decompress(txn, dictId, raw);

        if (outDictId) *outDictId = dictId;
        if (outCompressedSize) *outCompressedSize = raw.size();
        return buf;
    } else {
        throw herr("Unexpected first byte in EventPayload");
    }
}

// Return result only valid until one of: next call to getEventJson/decodeEventPayload, write to/closing of txn, or any action on decomp object

std::string_view getEventJson(lmdb::txn &txn, Decompressor &decomp, uint64_t levId) {
    std::string_view eventPayload;

    bool found = env.dbi_EventPayload.get(txn, lmdb::to_sv<uint64_t>(levId), eventPayload);
    if (!found) throw herr("couldn't find event in EventPayload");

    return getEventJson(txn, decomp, levId, eventPayload);
}

std::string_view getEventJson(lmdb::txn &txn, Decompressor &decomp, uint64_t levId, std::string_view eventPayload) {
    return decodeEventPayload(txn, decomp, eventPayload, nullptr, nullptr);
}




// Do not use externally: does not handle negentropy trees

bool deleteEventBasic(lmdb::txn &txn, uint64_t levId) {
    bool deleted = env.dbi_EventPayload.del(txn, lmdb::to_sv<uint64_t>(levId));
    env.delete_Event(txn, levId);
    return deleted;
}


static bool isEventABeforeEventB(const PackedEventView &a, const PackedEventView &b) {
    // If timestamps are equal, then according to NIP-01, the one with the *greatest* lexical id is considered "earlier" (ie, discarded).
    return a.created_at() < b.created_at() || (a.created_at() == b.created_at() && a.id() > b.id());
}


void writeEvents(lmdb::txn &txn, NegentropyFilterCache &neFilterCache, std::vector<EventToWrite> &evs, bool logDeletions) {
    std::sort(evs.begin(), evs.end(), [](auto &a, auto &b) {
        auto aC = a.createdAt();
        auto bC = b.createdAt();
        if (aC == bC) return a.id() < b.id();
        return aC < bC;
    });

    std::vector<uint64_t> levIdsToDelete;
    std::string tmpBuf;

    neFilterCache.ctx(txn, [&](const std::function<void(const PackedEventView &, bool)> &updateNegentropy){
        for (size_t i = 0; i < evs.size(); i++) {
            auto &ev = evs[i];

            PackedEventView packed(ev.packedStr);

            if (lookupEventById(txn, packed.id()) || (i != 0 && ev.id() == evs[i-1].id())) {
                ev.status = EventWriteStatus::Duplicate;
                continue;
            }

            if (env.lookup_Event__deletion(txn, std::string(packed.id()) + std::string(packed.pubkey()))) {
                ev.status = EventWriteStatus::Deleted;
                continue;
            }

            // NIP-59: a gift wrap is signed by a random key, so its recipient (p-tag) may have
            // deleted it via NIP-09. Block re-publication if such a deletion is on record.
            if (packed.kind() == 1059 || packed.kind() == 21059) {
                bool recipientDeleted = false;
                packed.foreachTag([&](char tagName, std::string_view tagVal){
                    if (tagName == 'p' && env.lookup_Event__deletion(txn, std::string(packed.id()) + std::string(tagVal))) {
                        recipientDeleted = true;
                        return false;
                    }
                    return true;
                });
                if (recipientDeleted) {
                    ev.status = EventWriteStatus::Deleted;
                    continue;
                }
            }

            if (isReplaceableKind(packed.kind()) || isParamReplaceableKind(packed.kind())) {
                std::optional<std::string> replace;

                packed.foreachTag([&](char tagName, std::string_view tagVal){
                    if (tagName != 'd') return true;
                    replace = std::string(tagVal);
                    return false;
                });

                if (replace) {
                    auto searchStr = std::string(packed.pubkey()) + *replace;
                    auto searchKey = makeKey_StringUint64(searchStr, packed.kind());

                    // Check if there is a newer event in the DB, or an older event to replace

                    env.generic_foreachFull(txn, env.dbi_Event__replace, searchKey, lmdb::to_sv<uint64_t>(MAX_U64), [&](auto k, auto v) {
                        if (k != searchKey) return false;

                        auto otherEv = lookupEventByLevId(txn, lmdb::from_sv<uint64_t>(v));
                        auto otherPacked = PackedEventView(otherEv.buf);

                        if (isEventABeforeEventB(packed, otherPacked)) {
                            ev.status = EventWriteStatus::Replaced;
                        } else {
                            if (logDeletions) LI << "Deleting event (d-tag). id=" << to_hex(otherPacked.id());
                            levIdsToDelete.push_back(otherEv.primaryKeyId);
                        }

                        return false;
                    }, true);

                    // If param-replaceable event is still accepted (pending write), check if there is a more recent deletion

                    if (isParamReplaceableKind(packed.kind()) && ev.status == EventWriteStatus::Pending) {
                        auto searchStr = sha256(std::to_string(packed.kind()) + ":" + to_hex(packed.pubkey()) + ":" + *replace).str();
                        auto searchKey = makeKey_StringUint64(searchStr, MAX_U64);

                        env.generic_foreachFull(txn, env.dbi_Event__replaceDeletion, searchKey, lmdb::to_sv<uint64_t>(MAX_U64), [&](auto k, auto v) {
                            ParsedKey_StringUint64 parsedKey(k);
                            if (parsedKey.s != searchStr) return false;

                            if (parsedKey.n >= packed.created_at()) {
                                ev.status = EventWriteStatus::Deleted;
                            }

                            return false;
                        }, true);
                    }
                }
            }

            if (packed.kind() == 5) {
                // Deletion event, delete all referenced events
                packed.foreachTag([&](char tagName, std::string_view tagVal){
                    if (tagName == 'e') {
                        auto otherEv = lookupEventById(txn, tagVal);
                        if (otherEv) {
                            auto otherPacked = PackedEventView(otherEv->buf);
                            bool canDelete = otherPacked.pubkey() == packed.pubkey();

                            // NIP-59: gift wraps (kind 1059/21059) are signed by a random one-time-use
                            // key, so the recipient is never the author. Per NIP-59, relays SHOULD delete
                            // such events whose p-tag matches the signer of a NIP-09 deletion.
                            if (!canDelete && (otherPacked.kind() == 1059 || otherPacked.kind() == 21059)) {
                                otherPacked.foreachTag([&](char otherTagName, std::string_view otherTagVal){
                                    if (otherTagName == 'p' && otherTagVal == packed.pubkey()) {
                                        canDelete = true;
                                        return false;
                                    }
                                    return true;
                                });
                            }

                            // NIP-09: publishing a deletion request against a deletion request has no effect.
                            // Removing the kind 5 would drop its deletion index and let those events be stored again.
                            if (otherPacked.kind() == 5) canDelete = false;

                            if (canDelete) {
                                if (logDeletions) LI << "Deleting event (kind 5, e-tag). id=" << to_hex(tagVal);
                                levIdsToDelete.push_back(otherEv->primaryKeyId);
                            }
                        }
                    } else if (tagName == 'a') {
                        try { // parsing a-tag can fail
                            auto [kind, pubkey, dTag] = parseATag(tagVal);

                            if (isParamReplaceableKind(kind) && pubkey == packed.pubkey()) {
                                auto searchKey = makeKey_StringUint64(pubkey + dTag, kind);

                                env.generic_foreachFull(txn, env.dbi_Event__replace, searchKey, lmdb::to_sv<uint64_t>(MAX_U64), [&](auto k, auto v) {
                                    if (k != searchKey) return false;

                                    auto otherEv = lookupEventByLevId(txn, lmdb::from_sv<uint64_t>(v));
                                    auto otherPacked = PackedEventView(otherEv.buf);

                                    if (otherPacked.created_at() <= packed.created_at()) {
                                        if (logDeletions) LI << "Deleting replaceable event (kind 5, a-tag). id=" << to_hex(otherPacked.id());
                                        levIdsToDelete.push_back(otherEv.primaryKeyId);
                                    }

                                    return false;
                                }, true);
                            }
                        } catch(...) {
                        }
                    }

                    return true;
                });
            }

            if (ev.status == EventWriteStatus::Pending) {
                ev.levId = env.insert_Event(txn, ev.packedStr);

                tmpBuf.clear();
                tmpBuf += '\x00';
                tmpBuf += ev.jsonStr;
                env.dbi_EventPayload.put(txn, lmdb::to_sv<uint64_t>(ev.levId), tmpBuf);

                updateNegentropy(PackedEventView(ev.packedStr), true);

                ev.status = EventWriteStatus::Written;

                // Deletions happen after event was written to ensure levIds are not reused

                for (auto levId : levIdsToDelete) {
                    auto evToDel = env.lookup_Event(txn, levId);
                    if (!evToDel) continue; // already deleted
                    updateNegentropy(PackedEventView(evToDel->buf), false);
                    deleteEventBasic(txn, levId);
                }

                levIdsToDelete.clear();
            }

            if (levIdsToDelete.size()) throw herr("unprocessed deletion");
        }
    });
}
