import os from "node:os";
import path from "node:path";
import { finalizeEvent, generateSecretKey, getPublicKey } from "@nostr/tools";
import { openWebSocket, WsClient } from "../utils/websocketClient.js";
import {
  writeConfig,
  cleanDb,
  runRelaySuite,
  config,
} from "../utils/relay.js";
import ids from "../utils/dummyIds.json" with { type: "json" };
import { bytesToHex, hexToBytes, signEvent } from "../utils/events.js";

const workDir = path.join(os.tmpdir(), "strfry-tests");
const relayDbDir = path.join(workDir, "auth-nip42-db");
const relayCfgPath = path.join(workDir, "authNip42.conf");
const relayPort = 40557;
const relayUrl = "wss://relay.test";

const pass = (msg) => console.log(`Pass: ${msg}`);

function expect(cond, msg) {
  if (!cond) throw new Error(msg);
}

function freshKey() {
  const secBytes = generateSecretKey();
  return { sec: bytesToHex(secBytes), pub: getPublicKey(secBytes) };
}

function signAuthored({ sec, kind, tags = [], content, created_at }) {
  return finalizeEvent(
    {
      kind,
      created_at: created_at ?? Math.floor(Date.now() / 1000),
      tags,
      content,
    },
    hexToBytes(sec),
  );
}

async function openAndChallenge(wsUrl) {
  const ws = await openWebSocket(wsUrl);
  const client = new WsClient(ws);
  client.send(["REQ", "challenge", { kinds: [4] }]);
  const auth = await client.waitFor((m) => m[0] === "AUTH");
  await client.waitFor((m) => m[0] === "CLOSED" && m[1] === "challenge");
  expect(typeof auth[1] === "string" && auth[1].length > 0, "expected an AUTH challenge");
  return { client, challenge: auth[1] };
}

async function sendAuth(client, challenge, sec, ageSeconds) {
  const createdAt = Math.floor(Date.now() / 1000) - ageSeconds;
  const ev = signEvent(challenge, relayUrl, sec, createdAt);
  client.send(["AUTH", ev]);
  return await client.waitFor((m) => m[0] === "OK" && m[1] === ev.id, 8_000);
}

async function publish(client, ev) {
  client.send(["EVENT", ev]);
  return await client.waitFor((m) => m[0] === "OK" && m[1] === ev.id, 8_000);
}

async function testAuthTimeWindow({ wsUrl }) {
  const cases = [
    { age: 30, accepted: true },
    { age: 90, accepted: true },
    { age: 300, accepted: true },
    { age: 590, accepted: true },
    { age: 610, accepted: false },
    { age: 700, accepted: false },
    { age: -300, accepted: true },
    { age: -590, accepted: true },
    { age: -610, accepted: false },
    { age: -700, accepted: false },
  ];
  const failures = [];

  for (const c of cases) {
    const label = `AUTH created_at now-(${c.age})`;
    const session = await openAndChallenge(wsUrl);
    try {
      const ok = await sendAuth(session.client, session.challenge, ids[0].sec, c.age);
      if (c.accepted) {
        if (ok[2] !== true) failures.push(`${label} should be accepted, got ${JSON.stringify(ok)}`);
      } else if (ok[2] !== false || !String(ok[3]).includes("created_at too far from current time")) {
        failures.push(`${label} should be rejected for the time window, got ${JSON.stringify(ok)}`);
      }
    } catch (e) {
      failures.push(`${label}: ${e.message}`);
    } finally {
      await session.client.close();
    }
  }

  if (failures.length) throw new Error(failures.join("\n"));
  pass("testAuthTimeWindow");
}

async function testSecondPubkeyIsAuthenticated({ wsUrl }) {
  const stranger = freshKey();
  const session = await openAndChallenge(wsUrl);
  const { client, challenge } = session;

  try {
    const storedSecond = signAuthored({
      sec: ids[1].sec,
      kind: 4,
      content: "stored-from-second",
    });
    const storedStranger = signAuthored({
      sec: stranger.sec,
      kind: 4,
      content: "stored-from-stranger",
    });
    const storedSecondOk = await publish(client, storedSecond);
    const storedStrangerOk = await publish(client, storedStranger);
    expect(storedSecondOk[2] === true, "kind 4 from the second key should be stored");
    expect(storedStrangerOk[2] === true, "kind 4 from an unauthenticated key should still be stored");

    const first = await sendAuth(client, challenge, ids[0].sec, 0);
    expect(first[2] === true, `first AUTH should succeed, got ${JSON.stringify(first)}`);

    const second = await sendAuth(client, challenge, ids[1].sec, 120);
    expect(second[2] === true, `second pubkey AUTH should succeed, got ${JSON.stringify(second)}`);

    const again = await sendAuth(client, challenge, ids[0].sec, 0);
    expect(again[2] === true, `re-AUTH of an existing pubkey should succeed, got ${JSON.stringify(again)}`);

    const protectedSecond = signAuthored({
      sec: ids[1].sec,
      kind: 1,
      tags: [["-"]],
      content: "protected-by-second",
    });
    const protectedStranger = signAuthored({
      sec: stranger.sec,
      kind: 1,
      tags: [["-"]],
      content: "protected-by-stranger",
    });
    const protectedSecondOk = await publish(client, protectedSecond);
    const protectedStrangerOk = await publish(client, protectedStranger);
    expect(protectedSecondOk[2] === true, "NIP-70 event from the second pubkey should be accepted");
    expect(
      protectedStrangerOk[2] === false && String(protectedStrangerOk[3]).includes("restricted"),
      `NIP-70 event from a third pubkey should be rejected, got ${JSON.stringify(protectedStrangerOk)}`,
    );

    client.send(["REQ", "both-keys", { kinds: [4] }]);
    const scan = await client.collectUntil((m) => m[0] === "EOSE" && m[1] === "both-keys", 8_000);
    const events = scan.filter((m) => m[0] === "EVENT" && m[1] === "both-keys").map((m) => m[2]);
    const pubs = new Set(events.map((ev) => ev.pubkey));
    expect(pubs.has(ids[0].pub), "restricted scan should include events from the first pubkey");
    expect(pubs.has(ids[1].pub), "restricted scan should include events from the second pubkey");
    expect(!pubs.has(stranger.pub), "restricted scan should hide events from an unauthenticated pubkey");

    client.send(["COUNT", "count-first", { kinds: [4], authors: [ids[0].pub] }]);
    const countFirst = await client.waitFor((m) => m[1] === "count-first", 8_000);
    expect(countFirst[0] === "COUNT" && Number.isFinite(countFirst[2]?.count), "COUNT scoped to the first pubkey should succeed");

    client.send(["COUNT", "count-second", { kinds: [4], authors: [ids[1].pub] }]);
    const countSecond = await client.waitFor((m) => m[1] === "count-second", 8_000);
    expect(countSecond[0] === "COUNT" && Number.isFinite(countSecond[2]?.count), "COUNT scoped to the second pubkey should succeed");

    client.send(["COUNT", "count-both", { kinds: [4], authors: [ids[0].pub, ids[1].pub] }]);
    const countBoth = await client.waitFor((m) => m[1] === "count-both", 8_000);
    expect(
      countBoth[0] === "COUNT" && Number.isFinite(countBoth[2]?.count) && countBoth[2].count >= 2,
      `COUNT scoped to both authenticated pubkeys should succeed, got ${JSON.stringify(countBoth)}`,
    );

    client.send(["COUNT", "count-stranger", { kinds: [4], authors: [stranger.pub] }]);
    const countStranger = await client.waitFor((m) => m[1] === "count-stranger", 8_000);
    expect(
      countStranger[0] === "CLOSED" && String(countStranger[2]).includes("count-failed"),
      `COUNT scoped to an unauthenticated pubkey should fail, got ${JSON.stringify(countStranger)}`,
    );

    client.send(["COUNT", "count-mixed", { kinds: [4], authors: [ids[0].pub, stranger.pub] }]);
    const countMixed = await client.waitFor((m) => m[1] === "count-mixed", 8_000);
    expect(
      countMixed[0] === "CLOSED" && String(countMixed[2]).includes("count-failed"),
      `COUNT that names an unauthenticated author should fail, got ${JSON.stringify(countMixed)}`,
    );

    client.send(["REQ", "live-both", { kinds: [4] }]);
    await client.waitFor((m) => m[0] === "EOSE" && m[1] === "live-both", 8_000);
    const liveFirst = signAuthored({ sec: ids[0].sec, kind: 4, content: "live-from-first" });
    const liveSecond = signAuthored({ sec: ids[1].sec, kind: 4, content: "live-from-second" });
    client.send(["EVENT", liveFirst]);
    client.send(["EVENT", liveSecond]);
    await client.waitFor(
      (m) => m[0] === "EVENT" && m[1] === "live-both" && m[2].content === "live-from-first",
      8_000,
    );
    await client.waitFor(
      (m) => m[0] === "EVENT" && m[1] === "live-both" && m[2].content === "live-from-second",
      8_000,
    );
  } finally {
    await client.close();
  }

  pass("testSecondPubkeyIsAuthenticated");
}

async function testMalformedAndAdversarialAuth({ wsUrl }) {
  const session = await openAndChallenge(wsUrl);
  const { client, challenge } = session;

  try {
    const first = await sendAuth(client, challenge, ids[0].sec, 0);
    expect(first[2] === true, `baseline AUTH should succeed, got ${JSON.stringify(first)}`);

    const wrongChallenge = signEvent("not-the-challenge", relayUrl, ids[1].sec);
    client.send(["AUTH", wrongChallenge]);
    const wrongChallengeOk = await client.waitFor((m) => m[0] === "OK" && m[1] === wrongChallenge.id, 8_000);
    expect(wrongChallengeOk[2] === false, `wrong challenge must be rejected, got ${JSON.stringify(wrongChallengeOk)}`);

    const wrongRelay = signEvent(challenge, "wss://other.example", ids[1].sec);
    client.send(["AUTH", wrongRelay]);
    const wrongRelayOk = await client.waitFor((m) => m[0] === "OK" && m[1] === wrongRelay.id, 8_000);
    expect(wrongRelayOk[2] === false, `wrong relay tag must be rejected, got ${JSON.stringify(wrongRelayOk)}`);

    const badSig = signEvent(challenge, relayUrl, ids[1].sec);
    badSig.sig = "00".repeat(64);
    client.send(["AUTH", badSig]);
    const badSigOk = await client.waitFor((m) => m[0] === "OK" && m[1] === badSig.id, 8_000);
    expect(badSigOk[2] === false, `bad signature must be rejected, got ${JSON.stringify(badSigOk)}`);

    const wrongKind = signAuthored({
      sec: ids[1].sec,
      kind: 1,
      tags: [["relay", relayUrl], ["challenge", challenge]],
      content: "",
    });
    client.send(["AUTH", wrongKind]);
    const wrongKindOk = await client.waitFor((m) => m[0] === "OK" && m[1] === wrongKind.id, 8_000);
    expect(wrongKindOk[2] === false, `non-22242 AUTH must be rejected, got ${JSON.stringify(wrongKindOk)}`);

    client.send(["AUTH", "not-an-event"]);
    const malformed = await client.waitFor((m) => m[0] === "OK" || m[0] === "NOTICE", 8_000);
    expect(
      malformed[0] === "NOTICE" || malformed[2] === false,
      `malformed AUTH must be rejected, got ${JSON.stringify(malformed)}`,
    );

    const protectedSecond = signAuthored({
      sec: ids[1].sec,
      kind: 1,
      tags: [["-"]],
      content: "protected-after-failed-auth",
    });
    const protectedOk = await publish(client, protectedSecond);
    expect(
      protectedOk[2] === false && String(protectedOk[3]).includes("restricted"),
      `failed AUTH must not authenticate the second pubkey, got ${JSON.stringify(protectedOk)}`,
    );

    const other = await openAndChallenge(wsUrl);
    try {
      const stolen = signEvent(challenge, relayUrl, ids[1].sec);
      other.client.send(["AUTH", stolen]);
      const stolenOk = await other.client.waitFor((m) => m[0] === "OK" && m[1] === stolen.id, 8_000);
      expect(stolenOk[2] === false, `a challenge from another connection must be rejected, got ${JSON.stringify(stolenOk)}`);
    } finally {
      await other.client.close();
    }
  } finally {
    await client.close();
  }

  const early = await openWebSocket(wsUrl);
  const earlyClient = new WsClient(early);
  try {
    const premature = signEvent("no-challenge-yet", relayUrl, ids[0].sec);
    earlyClient.send(["AUTH", premature]);
    const prematureOk = await earlyClient.waitFor((m) => m[0] === "OK" && m[1] === premature.id, 8_000);
    expect(prematureOk[2] === false, `AUTH before a challenge must be rejected, got ${JSON.stringify(prematureOk)}`);
  } finally {
    await earlyClient.close();
  }

  pass("testMalformedAndAdversarialAuth");
}

async function testAuthedPubkeyCap({ wsUrl }) {
  const session = await openAndChallenge(wsUrl);
  try {
    const keys = Array.from({ length: 9 }, () => freshKey());
    for (let i = 0; i < 8; i++) {
      const ok = await sendAuth(session.client, session.challenge, keys[i].sec, 0);
      expect(ok[2] === true, `pubkey ${i + 1} of 8 should authenticate, got ${JSON.stringify(ok)}`);
    }

    const again = await sendAuth(session.client, session.challenge, keys[0].sec, 0);
    expect(again[2] === true, "re-AUTH of a pubkey already in the set should stay accepted");

    const overflow = await sendAuth(session.client, session.challenge, keys[8].sec, 0);
    expect(
      overflow[2] === false && String(overflow[3]).includes("too many authenticated pubkeys"),
      `a 9th pubkey should be rejected, got ${JSON.stringify(overflow)}`,
    );
  } finally {
    await session.client.close();
  }

  pass("testAuthedPubkeyCap");
}

async function main() {
  console.log("* NIP-42 AUTH tests");
  cleanDb(relayDbDir);
  writeConfig(config(relayDbDir, relayPort, true), relayCfgPath);

  await runRelaySuite({
    relayConfigPath: relayCfgPath,
    relayPort,
    relayDbPath: relayDbDir,
    tests: async ({ wsUrl }) => {
      await testAuthTimeWindow({ wsUrl });
      await testSecondPubkeyIsAuthenticated({ wsUrl });
      await testMalformedAndAdversarialAuth({ wsUrl });
      await testAuthedPubkeyCap({ wsUrl });
    },
  });

  console.log("All NIP-42 AUTH tests passed!");
}

main().catch((err) => {
  console.error(err && err.stack ? err.stack : String(err));
  process.exit(1);
});
