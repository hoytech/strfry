import os from "node:os";
import path from "node:path";
import { spawn } from "node:child_process";
import { setTimeout as delay } from "node:timers/promises";
import { finalizeEvent } from "@nostr/tools";
import { openWsClient } from "../utils/websocketClient.js";
import {
  writeConfig,
  addEvent,
  cleanDb,
  runStrfry,
  runRelaySuite,
  config,
} from "../utils/relay.js";
import ids from "../utils/dummyIds.json" with { type: "json" };
import { hexToBytes, signEvent } from "../utils/events.js";

const workDir = path.join(os.tmpdir(), "strfry-tests");
const relayDbDir = path.join(workDir, "relay-db");
const syncDbDir = path.join(workDir, "sync-db");
const relayCfgPath = path.join(workDir, "readRestrictRelay.conf");
const syncCfgPath = path.join(workDir, "readRestrictSync.conf");
const streamDbDir = path.join(workDir, "stream-db");
const streamCfgPath = path.join(workDir, "readRestrictStream.conf");
const relayPort = 40553;

let authChallengeString = null;

const pass = (msg) => console.log(`Pass: ${msg}`);

async function waitForAuthenticatedConnections(expected) {
  const deadline = Date.now() + 4000;
  while (Date.now() < deadline) {
    const metrics = await (await fetch(`http://127.0.0.1:${relayPort}/metrics`)).text();
    const match = metrics.match(/^strfry_authenticated_connections_current (\d+)$/m);
    if (match && Number(match[1]) === expected) return;
    await new Promise((resolve) => setTimeout(resolve, 50));
  }
  throw new Error(`authenticated connection gauge did not reach ${expected}`);
}

// pre auth
async function testRestrictedReqAndCountRequireAuth({ wsUrl, client }) {
  client.send(["REQ", "restricted-req", { kinds: [4] }]);
  const authReq = await client.waitFor((m) => m[0] === "AUTH");
  expect(authReq[1] === authChallengeString, "REQ must reuse the initial challenge");
  expect(
    typeof authReq[1] === "string" && authReq[1].length > 0,
    "REQ must return AUTH challenge",
  );

  authChallengeString = authReq[1];

  const closedReq = await client.waitFor(
    (m) => m[0] === "CLOSED" && m[1] === "restricted-req",
  );
  expect(
    String(closedReq[2]).includes("auth-required"),
    "REQ must be closed with auth-required",
  );

  client.send(["COUNT", "restricted-count", { kinds: [4] }]);

  const authCount = await client.nextMessage();
  expect(authCount[0] === "AUTH" && authCount[1] === authChallengeString, "COUNT must reuse the initial challenge");

  const closedCount = await client.waitFor(
    (m) => m[0] === "CLOSED" && m[1] === "restricted-count",
  );
  expect(
    String(closedCount[2]).includes("auth-required"),
    "COUNT must be closed with auth-required",
  );
  pass("testRestrictedReqAndCountRequireAuth");
}

async function testInitialChallengeAndMixedRead({ wsUrl, client, publicEventId, restrictedEventId }) {
  const first = await client.nextMessage();
  expect(first[0] === "AUTH" && typeof first[1] === "string" && first[1].length > 0, "first frame must be an AUTH challenge");
  authChallengeString = first[1];
  const second = await openWsClient(wsUrl);
  try {
    const challenge = await second.nextMessage();
    expect(challenge[0] === "AUTH" && challenge[1] !== first[1], "connections must have distinct challenges");
  } finally {
    await second.close();
  }
  await waitForAuthenticatedConnections(0);
  const probe = await openWsClient(wsUrl);
  try {
    const challenge = await probe.nextMessage();
    const event = signEvent(challenge[1], "wss://relay.test", ids[0].sec);
    probe.send(["AUTH", event]);
    const response = await probe.waitFor((m) => m[0] === "OK" && m[1] === event.id);
    expect(response[2] === true, "probe authentication must succeed");
    await waitForAuthenticatedConnections(1);
  } finally {
    await probe.close();
  }
  await waitForAuthenticatedConnections(0);

  client.send(["REQ", "initial-mixed", { kinds: [1] }, { kinds: [4] }]);
  const messages = await client.collectUntil((m) => m[0] === "EOSE" && m[1] === "initial-mixed");
  const eventIds = messages.filter((m) => m[0] === "EVENT").map((m) => m[2].id);
  expect(eventIds.includes(publicEventId) && !eventIds.includes(restrictedEventId), "anonymous mixed read must expose only the public event");
  expect(messages.at(-1).length === 2 && !messages.some((m) => m[0] === "CLOSED"), "mixed read must stay open with ordinary EOSE");
  client.send(["CLOSE", "initial-mixed"]);

  const download = runStrfry(["download", wsUrl, "--filter", '{"kinds":[1]}'], { timeout: 10000 });
  expect(download.status === 0, `download failed: ${download.stderr}`);
  const downloaded = download.stdout.trim().split("\n").filter(Boolean).map((line) => JSON.parse(line).id);
  expect(downloaded.length === 1 && downloaded[0] === publicEventId, "download must ignore AUTH and return the public fixture");
}

async function testCountUnrestrictedAllowed({ wsUrl, client }) {
  client.send(["COUNT", "count-open", { kinds: [1] }]);
  const count = await client.waitFor(
    (m) => m[0] === "COUNT" && m[1] === "count-open",
    4_000,
  );
  expect(
    typeof count[2]?.count === "number",
    "COUNT on unrestricted kinds should return a count body",
  );
  pass("testCountUnrestrictedAllowed");
}

async function testReqWorkerFiltersRestrictedInitialScan({ wsUrl, client }) {
  client.send(["REQ", "mixed-initial", { kinds: [1, 4] }]);
  let msgs = await client.collectUntil(
    (m) => m[0] === "EOSE" && m[1] === "mixed-initial",
    4_000,
  );

  let events = msgs
    .filter((m) => m[0] === "EVENT" && m[1] === "mixed-initial")
    .map((m) => m[2]);
  let kinds = events.map((ev) => ev.kind);
  expect(
    kinds.length >= 1,
    "mixed initial REQ should return at least one event",
  );
  expect(
    kinds.every((k) => k === 1),
    "mixed initial REQ should not return restricted kind 4",
  );

  client.send(["REQ", "omitted-kinds", {}]);
  msgs = await client.collectUntil(
    (m) => m[0] === "EOSE" && m[1] === "omitted-kinds",
    4_000,
  );

  events = msgs
    .filter((m) => m[0] === "EVENT" && m[1] === "omitted-kinds")
    .map((m) => m[2]);
  kinds = events.map((ev) => ev.kind);
  expect(
    kinds.length >= 1,
    "REQ with omitted kinds should return at least one event",
  );
  expect(
    kinds.every((k) => k !== 4),
    "REQ with omitted kinds should not return restricted kind 4",
  );
  pass("testReqWorkerFiltersRestrictedInitialScan");
}

async function testReqMonitorFiltersRestrictedLiveEvents({ wsUrl, client }) {
  client.send(["REQ", "mixed-live", { kinds: [1, 4] }]);
  await client.waitFor((m) => m[0] === "EOSE" && m[1] === "mixed-live", 4_000);

  addEvent(relayCfgPath, {
    kind: 4,
    from: 0,
    tags: [["p", ids[1].pub]],
    content: "live-restricted",
  });
  addEvent(relayCfgPath, { kind: 1, from: 0, content: "live-public" });

  const firstLiveEvent = await client.waitFor(
    (m) =>
      m[0] === "EVENT" &&
      m[1] === "mixed-live" &&
      m[2].content === "live-public",
    5_000,
  );
  expect(
    firstLiveEvent[2].kind === 1,
    "live mixed REQ should deliver kind 1 event",
  );

  pass("testReqMonitorFiltersRestrictedLiveEvents");
}

function testNegentropyMixedFilterBlocksRestrictedWithoutAuth({ wsUrl }) {
  cleanDb(syncDbDir);
  writeConfig(config(syncDbDir, 40555), syncCfgPath);

  const syncRes = runStrfry(
    [
      "--config",
      syncCfgPath,
      "sync",
      wsUrl,
      "--filter",
      '{"kinds":[1,4]}',
      "--print-missing",
      "--timeout",
      "10",
    ],
    { stdio: ["ignore", "pipe", "pipe"] },
  );

  if (syncRes.status !== 0) {
    throw new Error(
      `mixed negentropy sync failed: ${syncRes.stderr || syncRes.stdout}`,
    );
  }

  const needLines = syncRes.stdout
    .trim()
    .split("\n")
    .filter((line) => line.startsWith("need,"));
  expect(
    needLines.length === 2,
    "mixed negentropy sync should only expose non-restricted event ids",
  );
  pass("testNegentropyMixedFilterBlocksRestrictedWithoutAuth");
}

function testNegentropyRestrictedFilterRequiresAuth({ wsUrl }) {
  cleanDb(syncDbDir);
  writeConfig(config(syncDbDir, 40555), syncCfgPath);

  const syncRes = runStrfry(
    [
      "--config",
      syncCfgPath,
      "sync",
      wsUrl,
      "--filter",
      '{"kinds":[4]}',
      "--print-missing",
      "--timeout",
      "10",
    ],
    { stdio: ["ignore", "pipe", "pipe"] },
  );

  expect(
    syncRes.status !== 0,
    "restricted negentropy sync should fail without auth",
  );
  const logs = `${syncRes.stdout}\n${syncRes.stderr}`;
  expect(
    logs.includes("NEG-ERR") && logs.includes("auth-required"),
    "restricted negentropy sync should fail with auth-required NEG-ERR",
  );
  pass("testNegentropyRestrictedFilterRequiresAuth");
}

// post auth

async function testRestrictedFilterReturnsAllIfAuthenticatedAndInvolvementNotRequired({
  wsUrl,
  client,
  publicEventId,
  restrictedEventId,
}) {
  // send AUTH message with challenge string
  const authEvent = signEvent(
    authChallengeString,
    "wss://relay.test",
    ids[0].sec,
  );
  client.send(["AUTH", authEvent]);

  const authOk = await client.waitFor(
    (m) => m[3] === "successfully authenticated",
    10000,
  );

  expect(
    authOk[0] === "OK" && authOk[1] === authEvent.id && authOk[2] === true,
    "AUTH should return 'successfully authenticated' with 'ok' status",
  );

  client.send(["REQ", "mixed-auth", { kinds: [1] }, { kinds: [4] }]);
  const mixed = await client.collectUntil((m) => m[0] === "EOSE" && m[1] === "mixed-auth");
  const mixedIds = mixed.filter((m) => m[0] === "EVENT" && m[1] === "mixed-auth").map((m) => m[2].id);
  expect(mixedIds.includes(publicEventId) && mixedIds.includes(restrictedEventId), "authenticated mixed read must return both fixtures");
  client.send(["CLOSE", "mixed-auth"]);

  // send REQ with mixed filter
  client.send(["REQ", "restricted-auth", { kinds: [4] }]);
  const msgs = await client.collectUntil(
    (m) => m[0] === "EOSE" && m[1] === "restricted-auth",
    4_000,
  );

  const events = msgs
    .filter((m) => m[0] === "EVENT" && m[1] === "restricted-auth")
    .map((m) => m[2]);

  const kinds = events.map((ev) => ev.kind);
  expect(
    kinds.length >= 1,
    "restricted authenticated REQ should return at least one event",
  );
  expect(
    kinds.includes(4),
    "restricted authenticated REQ should return restricted kind 4 events",
  );
  pass(
    "testRestrictedFilterReturnsAllIfAuthenticatedAndInvolvementNotRequired",
  );
}

async function testRestrictedFilterCountAuthenticatedNotScoped({
  wsUrl,
  client,
}) {
  client.send(["COUNT", "count-restricted-unscoped", { kinds: [4] }]);
  const count = await client.waitFor(
    (m) => m[1] === "count-restricted-unscoped",
    4_000,
  );
  expect(
    count[0] === "COUNT",
    "COUNT must be successful when authenticated and restrictReadToInvolvedPubkey is false",
  );
  pass("testRestrictedFilterCountAuthenticatedNotScoped");
}

async function testOnlyReturnsMyOwnEventsIfInvolvedRequired({ wsUrl, client }) {
  client.send(["REQ", "only-my-own", {}]);
  const msgs = await client.collectUntil(
    (m) => m[0] === "EOSE" && m[1] === "only-my-own",
    4_000,
  );

  const events = msgs
    .filter((m) => m[0] === "EVENT" && m[1] === "only-my-own")
    .map((m) => m[2]);

  expect(
    events.every((ev) => ev.pubkey === ids[0].pub),
    "Must only return my own events when restrictReadToInvolvedPubkey is set",
  );

  pass("testOnlyReturnsMyOwnEventsIfInvolvedRequired");
}

async function testCountFailsWhenFilterNotFullyScopedIfInvolvedRequired({
  wsUrl,
  client,
}) {
  client.send(["COUNT", "failing-count", { kinds: [4] }]);

  const msg = await client.waitFor((m) => m[1] === "failing-count");

  expect(String(msg[2]).includes("count-failed"));

  pass("testCountFailsWhenFilterNotFullyScopedIfInvolvedRequired");
}

async function testCountSuccessfulWhenFilterFullyScoped({ wsUrl, client }) {
  client.send([
    "COUNT",
    "succeeding-count",
    { kinds: [4], authors: [ids[0].pub] },
  ]);

  const msg = await client.waitFor((m) => m[1] === "succeeding-count");

  expect(
    Number.isFinite(msg[2].count),
    "returned count should be a valid number",
  );

  pass("testCountSuccessFulWhenFilterFullyScoped");
}

function expect(cond, msg) {
  if (!cond) throw new Error(msg);
}

async function testStreamIgnoresAuth({ wsUrl }) {
  cleanDb(streamDbDir);
  writeConfig(config(streamDbDir, 40556), streamCfgPath);
  const child = spawn("./strfry", ["--config", streamCfgPath, "stream", wsUrl, "--dir", "down"], {
    stdio: ["ignore", "pipe", "pipe"],
  });
  let output = "";
  child.stdout.on("data", (chunk) => { output += chunk; });
  child.stderr.on("data", (chunk) => { output += chunk; });
  try {
    const deadline = Date.now() + 10000;
    while (Date.now() < deadline) {
      if (child.exitCode !== null) throw new Error(`stream exited: ${output}`);
      const event = finalizeEvent({
        kind: 1,
        content: `stream-probe-${Date.now()}`,
        created_at: Math.floor(Date.now() / 1000),
        tags: [],
      }, hexToBytes(ids[0].sec));
      const imported = runStrfry(["--config", relayCfgPath, "import"], {
        input: JSON.stringify(event) + "\n",
        stdio: ["pipe", "ignore", "pipe"],
      });
      expect(imported.status === 0, `stream probe import failed: ${imported.stderr}`);
      await delay(250);
      const scan = runStrfry(["--config", streamCfgPath, "scan", '{"kinds":[1]}']);
      expect(scan.status === 0, `stream scan failed: ${scan.stderr}`);
      const eventIds = scan.stdout.trim().split("\n").filter(Boolean).map((line) => JSON.parse(line).id);
      if (eventIds.includes(event.id)) {
        expect(!output.includes("unexpected first element"), "stream must accept AUTH frames");
        return;
      }
    }
    throw new Error(`stream did not receive a public event: ${output}`);
  } finally {
    if (child.exitCode === null) {
      child.kill("SIGTERM");
      await Promise.race([new Promise((resolve) => child.once("exit", resolve)), delay(2000)]);
      if (child.exitCode === null) child.kill("SIGKILL");
    }
  }
}

async function main() {
  console.log("* read restriction relay integration tests");

  cleanDb(syncDbDir);
  writeConfig(config(syncDbDir, 40555), syncCfgPath);
  writeConfig(config(relayDbDir, relayPort, false), relayCfgPath);

  await runRelaySuite({
    relayConfigPath: relayCfgPath,
    relayPort: relayPort,
    relayDbPath: relayDbDir,
    tests: async ({ wsUrl, client, publicEventId, restrictedEventId }) => {
      await testInitialChallengeAndMixedRead({ wsUrl, client, publicEventId, restrictedEventId });
      await testRestrictedReqAndCountRequireAuth({ wsUrl, client });
      await testCountUnrestrictedAllowed({ wsUrl, client });
      await testReqWorkerFiltersRestrictedInitialScan({ wsUrl, client });
      await testReqMonitorFiltersRestrictedLiveEvents({ wsUrl, client });
      testNegentropyMixedFilterBlocksRestrictedWithoutAuth({ wsUrl });
      testNegentropyRestrictedFilterRequiresAuth({ wsUrl });
      await testRestrictedFilterReturnsAllIfAuthenticatedAndInvolvementNotRequired(
        { wsUrl, client, publicEventId, restrictedEventId },
      );
      await testRestrictedFilterCountAuthenticatedNotScoped({ wsUrl, client });
      writeConfig(config(relayDbDir, relayPort, true), relayCfgPath);
      console.log("Writing new config, wait...");
      await new Promise((resolve) => setTimeout(resolve, 3000));
      await testOnlyReturnsMyOwnEventsIfInvolvedRequired({ wsUrl, client });
      await testCountFailsWhenFilterNotFullyScopedIfInvolvedRequired({
        wsUrl,
        client,
      });
      await testCountSuccessfulWhenFilterFullyScoped({ wsUrl, client });
    },
  });

  writeConfig(config(relayDbDir, relayPort, false), relayCfgPath);
  await runRelaySuite({ relayConfigPath: relayCfgPath, relayPort, relayDbPath: relayDbDir, tests: testStreamIgnoresAuth });

  for (const options of [
    { restrictedReadKinds: "" },
    { restrictedReadKinds: " , , " },
    { authEnabled: false },
    { authServiceUrl: "" },
  ]) {
    writeConfig(config(relayDbDir, relayPort, false, options), relayCfgPath);
    await runRelaySuite({
      relayConfigPath: relayCfgPath,
      relayPort,
      relayDbPath: relayDbDir,
      tests: async ({ client, publicEventId }) => {
        client.send(["REQ", "public-only", { kinds: [1] }]);
        const messages = await client.collectUntil((m) => m[0] === "EOSE" && m[1] === "public-only");
        expect(!messages.some((m) => m[0] === "AUTH"), `unexpected AUTH for ${JSON.stringify(options)}`);
        expect(messages.some((m) => m[0] === "EVENT" && m[2].id === publicEventId), "public fixture must remain visible");
      },
    });
  }
  console.log("All read restriction tests passed!");
}

main().catch((err) => {
  console.error(err && err.stack ? err.stack : String(err));
  process.exit(1);
});
