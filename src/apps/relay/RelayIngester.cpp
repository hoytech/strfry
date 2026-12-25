#include "RelayServer.h"
#include "jsonParseUtils.h"
#include "ReadRestrictor.h"
#include <mutex>
#include <unordered_map>

// Optional rate limiting of REQ/COUNT messages, to defend against floods and
// reconnection storms. Config-gated by relay__maxReqPerIPPerDecaSec and
// relay__maxReqPerDecaSecGlobal (both 0 = disabled). Counters are tracked in
// fixed 10-second windows; stale per-IP entries are pruned once per window.
namespace reqRateLimit {
    struct Window {
        uint64_t windowStart = 0; // 10-second window index
        uint64_t count = 0;
        bool logged = false;
    };

    static std::mutex mtx;
    static std::unordered_map<std::string, Window> perIP;
    static Window global;
}


// The JSON parser recurses once per nesting level, and a client message may open
// one level per byte. Nothing in the protocol nests deeper than an event's tags
// (four levels), so the depth is bounded here, well before the stack is at stake.
template <typename Consumer>
using BoundedNesting = tao::json::events::limit_nesting_depth<Consumer, 64>;


void RelayServer::runIngester(ThreadPool<MsgIngester>::Thread &thr) {
    RelayServerCtx rsctx;

    while(1) {
        auto newMsgs = thr.inbox.pop_all();

        auto txn = env.txn_ro();

        std::vector<MsgWriter> writerMsgs;

        for (auto &newMsg : newMsgs) {
            if (auto msg = std::get_if<MsgIngester::ClientMessage>(&newMsg.msg)) {
                try {
                    if (msg->payload.starts_with('[')) {
                        auto payload = tao::json::from_string<BoundedNesting>(msg->payload);

                        if (cfg().relay__logging__dumpInAll) LI << "[" << msg->connId << "] dumpInAll: " << msg->payload; 

                        auto &arr = jsonGetArray(payload, "message is not an array");
                        if (arr.size() < 2) throw herr("too few array elements");

                        auto &cmd = jsonGetString(arr[0], "first element not a command like REQ");

                        if (cmd == "EVENT") {
                            PROM_INC_CLIENT_MSG(cmd);
                            if (cfg().relay__logging__dumpInEvents) LI << "[" << msg->connId << "] dumpInEvent: " << msg->payload; 

                            try {
                                ingesterProcessEvent(txn, rsctx, msg->connId, msg->ipAddr, arr[1], writerMsgs);
                            } catch (std::exception &e) {
                                sendOKResponse(msg->connId, arr[1].is_object() && arr[1].at("id").is_string() ? arr[1].at("id").get_string() : "?",
                                               false, std::string("invalid: ") + e.what());
                                if (cfg().relay__logging__invalidEvents) LI << "Rejected invalid event: " << e.what();
                            }
                        } else if (cmd == "AUTH") {
                            PROM_INC_CLIENT_MSG(cmd);
                            if (cfg().relay__logging__dumpInAll) LI << "[" << msg->connId << "] dumpInAuth: " << msg->payload;

                            try {
                                ingesterProcessAuth(rsctx, msg->connId, arr[1]);
                            } catch (std::exception &e) {
                                PrometheusMetrics::getInstance().authFailureTotal.inc();
                                sendOKResponse(msg->connId, arr[1].is_object() && arr[1].at("id").is_string() ? arr[1].at("id").get_string() : "?",
                                               false, std::string("error: ") + e.what());
                            }
                        } else if (cmd == "REQ" || cmd == "COUNT") {
                            PROM_INC_CLIENT_MSG(cmd);
                            if (cfg().relay__logging__dumpInReqs) LI << "[" << msg->connId << "] dumpInReq: " << msg->payload; 

                            std::string subIdStr;

                            try {
                                subIdStr = jsonGetString(arr[1], "subscription id was not a string");

                                {
                                    const uint64_t maxPerIP = cfg().relay__maxReqPerIPPerDecaSec;
                                    const uint64_t maxGlobal = cfg().relay__maxReqPerDecaSecGlobal;

                                    if (maxPerIP > 0 || maxGlobal > 0) {
                                        const uint64_t win = hoytech::curr_time_us() / 10'000'000;
                                        std::lock_guard<std::mutex> lock(reqRateLimit::mtx);

                                        if (reqRateLimit::global.windowStart != win) {
                                            // new window: reset global counter, prune per-IP entries stale for >60s
                                            for (auto it = reqRateLimit::perIP.begin(); it != reqRateLimit::perIP.end(); ) {
                                                if (win - it->second.windowStart > 6) it = reqRateLimit::perIP.erase(it);
                                                else ++it;
                                            }
                                            reqRateLimit::global.windowStart = win;
                                            reqRateLimit::global.count = 0;
                                            reqRateLimit::global.logged = false;
                                        }

                                        if (maxGlobal > 0) reqRateLimit::global.count++;

                                        if (maxPerIP > 0) {
                                            auto &w = reqRateLimit::perIP[msg->ipAddr];
                                            if (w.windowStart != win) { w.windowStart = win; w.count = 0; w.logged = false; }
                                            w.count++;

                                            if (w.count > maxPerIP) {
                                                sendClosedError(msg->connId, subIdStr, "rate-limited: too many requests, slow down");
                                                if (!w.logged) {
                                                    LI << "REQ per-IP rate-limit: ip=" << renderIP(msg->ipAddr) << " connId=" << msg->connId << " count=" << w.count;
                                                    w.logged = true;
                                                }
                                                continue;
                                            }
                                        }

                                        if (maxGlobal > 0 && reqRateLimit::global.count > maxGlobal) {
                                            sendClosedError(msg->connId, subIdStr, "rate-limited: server busy, retry later");
                                            if (!reqRateLimit::global.logged) {
                                                LI << "REQ global load-shed: ip=" << renderIP(msg->ipAddr) << " connId=" << msg->connId << " count=" << reqRateLimit::global.count;
                                                reqRateLimit::global.logged = true;
                                            }
                                            continue;
                                        }
                                    }
                                }

                                ingesterProcessReq(txn, rsctx, msg->connId, arr, cmd == "COUNT", subIdStr);
                            } catch (std::exception &e) {
                                if (subIdStr.size()) sendClosedError(msg->connId, subIdStr, std::string("bad req: ") + e.what());
                                else sendNoticeError(msg->connId, std::string("bad req: ") + e.what());
                            }
                        } else if (cmd == "CLOSE") {
                            PROM_INC_CLIENT_MSG(cmd);
                            if (cfg().relay__logging__dumpInReqs) LI << "[" << msg->connId << "] dumpInReq: " << msg->payload; 

                            try {
                                ingesterProcessClose(txn, msg->connId, arr);
                            } catch (std::exception &e) {
                                sendNoticeError(msg->connId, std::string("bad close: ") + e.what());
                            }
                        } else if (cmd == "NEG-OPEN" || cmd == "NEG-MSG" || cmd == "NEG-CLOSE") {
                            PROM_INC_CLIENT_MSG(cmd);
                            if (!cfg().relay__negentropy__enabled) throw herr("negentropy disabled");

                            try {
                                ingesterProcessNegentropy(txn, rsctx, msg->connId, arr);
                            } catch (std::exception &e) {
                                sendNoticeError(msg->connId, std::string("negentropy error: ") + e.what());
                            }
                        } else {
                            throw herr("unknown cmd");
                        }
                    } else if (msg->payload == "\n") {
                        // Do nothing.
                        // This is for when someone is just sending newlines on websocat for debugging purposes.
                    } else {
                        throw herr("unparseable message");
                    }
                } catch (std::exception &e) {
                    sendNoticeError(msg->connId, std::string("bad msg: ") + e.what());
                }
            } else if (auto msg = std::get_if<MsgIngester::CloseConn>(&newMsg.msg)) {
                auto connId = msg->connId;

                PrometheusMetrics::getInstance().authenticatedConnections.dec();
                rsctx.connIdToAuthSession.erase(connId);

                tpWriter.dispatch(connId, MsgWriter{MsgWriter::CloseConn{connId}});
                tpReqWorker.dispatch(connId, MsgReqWorker{MsgReqWorker::CloseConn{connId}});
                tpNegentropy.dispatch(connId, MsgNegentropy{MsgNegentropy::CloseConn{connId}});
            }
        }

        if (writerMsgs.size()) {
            tpWriter.dispatchMulti(0, writerMsgs);
        }
    }
}

void RelayServer::ingesterProcessEvent(lmdb::txn &txn, RelayServerCtx &rsctx, uint64_t connId, std::string ipAddr, const tao::json::value &origJson, std::vector<MsgWriter> &output) {
    std::string packedStr, jsonStr;

    parseAndVerifyEvent(origJson, rsctx.secpCtx, true, true, packedStr, jsonStr);

    PackedEventView packed(packedStr);
    Bytes32 authedPubkey;

    {
        // discard reposts that embed protected events
        if (packed.kind() == 6 || packed.kind() == 16) {
            if (origJson.at("content").get_string().find("[\"-\"]") != std::string::npos) {
                auto idHex = to_hex(packed.id());
                LI << "Repost embedded a protected event, blocking: " << idHex;
                sendOKResponse(connId, idHex, false, "blocked: reposts can't embed protected events");
                return;
            }
        }

        bool foundProtected = false;

        packed.foreachTag([&](char tagName, std::string_view){
            if (tagName == '-') {
                foundProtected = true;
                return false;
            }
            return true;
        });

        if (foundProtected) {
            // NIP-70 protected events must be rejected unless published by an authenticated public key
            // that matches the event author, so we do all the AUTH flow here

            auto idHex = to_hex(packed.id());

            if (!cfg().relay__auth__enabled) {
                LI << "[" << connId << "] Protected event and auth disabled, rejecting: " << idHex;
                sendOKResponse(connId, idHex, false, "blocked: event marked as protected");
                return;
            }

            if (cfg().relay__auth__serviceUrl.empty()) {
                // If we don't have a serviceUrl, just fail
                LI << "[" << connId << "] Protected event and no serviceUrl configured, rejecting: " << idHex;
                sendOKResponse(connId, idHex, false, "blocked: event marked as protected");
                return;
            }

            auto it = rsctx.connIdToAuthSession.find(connId);

            if (it == rsctx.connIdToAuthSession.end()) {
                // we haven't sent an AUTH event for this, so first we generate a challenge for this connection
                auto challenge = rsctx.challengeGenerator.get();
                
                rsctx.connIdToAuthSession.emplace(connId, challenge);

                LI << "[" << connId << "] Protected event, requesting AUTH: " << idHex;
                sendAuthChallenge(connId, challenge);
                sendOKResponse(connId, idHex, false, "auth-required: event marked as protected");
                return;
            }

            const auto &as = it->second;

            if (!as.isAuthed()) {
                // not authenticated
                LI << "[" << connId << "] Protected event, AUTH already requested: " << idHex;
                sendOKResponse(connId, idHex, false, "auth-required: event marked as protected");
                return;
            } else if (as.authed != packed.pubkey()) {
                // authenticated as someone else
                sendOKResponse(connId, idHex, false, "restricted: must be published by the author");
                return;
            }

            // otherwise we proceed to accept the event
            authedPubkey = as.authed;
        }
    }

    {
        auto existing = lookupEventById(txn, packed.id());
        if (existing) {
            auto hexId = to_hex(packed.id());
            LI << "[" << connId << "] Duplicate event, skipping: " << hexId;
            sendOKResponse(connId, hexId, true, "duplicate: have this event");
            return;
        }
    }

    output.emplace_back(MsgWriter{MsgWriter::AddEvent{connId, std::move(ipAddr), std::move(packedStr), std::move(jsonStr), authedPubkey}});
}

void RelayServer::ingesterProcessReq(lmdb::txn &txn, RelayServerCtx &rsctx, uint64_t connId, const tao::json::value &arr, bool countOnly, std::string &outSubIdStr) {
    if (arr.get_array().size() < 2 + 1) throw herr("arr too small");
    outSubIdStr = jsonGetString(arr[1], "subscription id was not a string");
    if (arr.get_array().size() > 2 + cfg().relay__maxReqFilterSize) throw herr("arr too big");

    uint64_t maxFilterLimit;

    if (countOnly) {
        // + 1 so we can distinguish exact count versus limit exceeded
        maxFilterLimit = cfg().relay__maxFilterLimitCount + 1;
        if (maxFilterLimit == 1) throw herr("COUNT disabled");
    } else {
        maxFilterLimit = cfg().relay__maxFilterLimit;
    }

    NostrFilterGroup filterGroup = NostrFilterGroup::fromReq(arr, maxFilterLimit);

    try {
        rsctx.filterValidator.validate(filterGroup);
    } catch (std::exception &e) {
        throw herr("filter validation failed: ", e.what());
    }

    auto it = rsctx.connIdToAuthSession.find(connId);
    bool hasSession = it != rsctx.connIdToAuthSession.end();
    bool isAuthed = hasSession && !it->second.authed.isNull();
    bool shouldRejectReq = false;

    if (countOnly) {
        // COUNT can't be filtered per event, so a restricted-kind filter must be
        // scoped to the client's own pubkeys via authors/#p.
        shouldRejectReq = !ReadRestrictor::isFilterAllowedToCount(filterGroup, isAuthed ? it->second.authed : Bytes32());
    } else {
        // if the filter group contains no filter that has a kind that is not restricted,
        // that means an unauthenticated client won't be able to see anything
        if (ReadRestrictor::isFilterGroupFullyRestricted(filterGroup)) {
            shouldRejectReq = !isAuthed;
        }
    }

    if (shouldRejectReq) {
        if (!hasSession) {
            auto challenge = rsctx.challengeGenerator.get();
            rsctx.connIdToAuthSession.emplace(connId, challenge);
            LI << "[" << connId << "] Requesting initial AUTH";
            sendAuthChallenge(connId, challenge);
            sendClosedError(connId, outSubIdStr, "auth-required: requested filter requires authentication");
        } else if (countOnly && isAuthed) {
            sendClosedError(connId, outSubIdStr, "count-failed: can only count events you are involved in");
        } else {
            auto challenge = it->second.challengeSv();
            sendAuthChallenge(connId, challenge);
            sendClosedError(connId, outSubIdStr, "auth-required: requested filter requires authentication");
        }
        return;
    }

    Subscription sub(connId, outSubIdStr, std::move(filterGroup), countOnly);

    tpReqWorker.dispatch(connId, MsgReqWorker{MsgReqWorker::NewSub{std::move(sub)}});
}

void RelayServer::ingesterProcessClose(lmdb::txn &txn, uint64_t connId, const tao::json::value &arr) {
    if (arr.get_array().size() != 2) throw herr("arr too small/big");

    tpReqWorker.dispatch(connId, MsgReqWorker{MsgReqWorker::RemoveSub{connId, SubId(jsonGetString(arr[1], "CLOSE subscription id was not a string"))}});
}

static std::string normalizeRelayUrl(std::string_view url) {
    auto pos = url.find("://");
    if (pos != std::string_view::npos) url.remove_prefix(pos + 3);
    pos = url.find_first_of("/?#");
    if (pos != std::string_view::npos) url = url.substr(0, pos);
    std::string result(url);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c){ return std::tolower(c); });
    return result;
}

void RelayServer::ingesterProcessAuth(RelayServerCtx &rsctx, uint64_t connId, const tao::json::value &eventJson) {
    if (cfg().relay__auth__serviceUrl.empty()) throw herr("relay needs serviceUrl to be configured before AUTH can work");

    std::string packedStr, jsonStr;
    // Note: kind 22242 is ephemeral, so parseAndVerifyEvent() also applies
    // the stricter ephemeral recency check here.
    parseAndVerifyEvent(eventJson, rsctx.secpCtx, true, true, packedStr, jsonStr);

    PackedEventView packed(packedStr);

    if (packed.kind() != 22242) throw herr("wrong event kind, expected 22242");

    auto it = rsctx.connIdToAuthSession.find(connId);
    if (it == rsctx.connIdToAuthSession.end()) throw herr("no auth status available for connection");

    auto &as = it->second;

    if (as.isAuthed()) throw herr("already authenticated");

    bool foundChallenge = false;
    bool foundCorrectRelayUrl = false;

    std::string normalizedServiceUrl = normalizeRelayUrl(cfg().relay__auth__serviceUrl);

    for (const auto &tagj : eventJson.at("tags").get_array()) {
        const auto &tag = tagj.get_array();
        if (tag.size() < 2) continue;
        const auto name = tag[0].as<std::string_view>();
        const auto value = tag[1].as<std::string_view>();
        if (name == "relay" && normalizeRelayUrl(value) == normalizedServiceUrl) {
            foundCorrectRelayUrl = true;
        } else if (name == "challenge" && value == as.challengeSv()) {
            foundChallenge = true;
        }
    }

    if (!foundChallenge) throw herr("challenge string mismatch");
    if (!foundCorrectRelayUrl) throw herr("incorrect or missing relay tag, expected: " + cfg().relay__auth__serviceUrl);

    // set the connection as authenticated with this pubkey
    as.markAuthed(packed.pubkey());
    tpReqWorker.dispatch(connId, MsgReqWorker{MsgReqWorker::SetAuth{connId, packed.pubkey()}});
    tpReqMonitor.dispatch(connId, MsgReqMonitor{MsgReqMonitor::SetAuth{connId, packed.pubkey()}});
    PrometheusMetrics::getInstance().authSuccessTotal.inc();
    PrometheusMetrics::getInstance().authenticatedConnections.inc();

    LI << "[" << connId << "] AUTHed as " << to_hex(packed.pubkey());
    sendOKResponse(connId, to_hex(packed.id()), true, "successfully authenticated");
}

void RelayServer::ingesterProcessNegentropy(lmdb::txn &txn, RelayServerCtx &rsctx, uint64_t connId, const tao::json::value &arr) {
    const auto &vals = arr.get_array();

    if (vals.size() < 2) throw herr("negentropy query missing elements");

    const auto &cmd = jsonGetString(vals[0], "negentropy command was not a string");
    const auto &subscriptionStr = jsonGetString(vals[1], "NEG subscription id was not a string");

    if (cmd == "NEG-OPEN") {
        if (vals.size() < 4) throw herr("negentropy query missing elements");

        auto maxFilterLimit = cfg().relay__negentropy__maxSyncEvents + 1;

        auto filterJson = vals[2];
        if (!filterJson.is_object()) throw herr("negentropy filter must be an object");

        NostrFilterGroup filter(filterJson, maxFilterLimit);

        // if the filter group contains no filter that has a kind that is not restricted,
        // that means an unauthenticated client won't be able to see anything
        if (ReadRestrictor::isFilterGroupFullyRestricted(filter)) {
            auto it = rsctx.connIdToAuthSession.find(connId);
            bool hasSession = it != rsctx.connIdToAuthSession.end();
            bool isAuthed = hasSession && !it->second.authed.isNull();
            if (!isAuthed) {
                std::string challenge;
                if (!hasSession) {
                    challenge = rsctx.challengeGenerator.get();
                    rsctx.connIdToAuthSession.emplace(connId, challenge);
                    LI << "[" << connId << "] Requesting initial AUTH";
                } else {
                    challenge = it->second.challengeSv();
                }
                sendAuthChallenge(connId, challenge);
                PROM_INC_RELAY_MSG("NEG-ERR");
                sendToConn(connId, tao::json::to_string(tao::json::value::array({
                    "NEG-ERR",
                    subscriptionStr,
                    "auth-required: requested filter requires authentication"
                })));
                return;
            }
        }

        Subscription sub(connId, subscriptionStr, std::move(filter));

        filterJson.get_object().erase("since");
        filterJson.get_object().erase("until");
        std::string filterStr = tao::json::to_string(filterJson);

        std::string negPayload = from_hex(jsonGetString(vals[3], "negentropy payload not a string"));

        tpNegentropy.dispatch(connId, MsgNegentropy{MsgNegentropy::NegOpen{std::move(sub), std::move(filterStr), std::move(negPayload)}});
    } else if (cmd == "NEG-MSG") {
        if (vals.size() < 3) throw herr("negentropy message missing elements");

        std::string negPayload = from_hex(jsonGetString(vals[2], "negentropy payload not a string"));
        tpNegentropy.dispatch(connId, MsgNegentropy{MsgNegentropy::NegMsg{connId, SubId(subscriptionStr), std::move(negPayload)}});
    } else if (cmd == "NEG-CLOSE") {
        tpNegentropy.dispatch(connId, MsgNegentropy{MsgNegentropy::NegClose{connId, SubId(subscriptionStr)}});
    } else {
        throw herr("unknown command");
    }
}
