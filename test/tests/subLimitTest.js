import os from "node:os";
import path from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { openWebSocket, WsClient } from "../utils/websocketClient.js";
import {
  writeConfig,
  cleanDb,
  runRelaySuite,
} from "../utils/relay.js";

const workDir = path.join(os.tmpdir(), "strfry-tests");
const relayDbDir = path.join(workDir, "sub-limit-db");
const relayCfgPath = path.join(workDir, "subLimitRelay.conf");
const relayPort = 40556;
const maxSubs = 2;

const pass = (msg) => console.log(`Pass: ${msg}`);

function expect(cond, msg) {
  if (!cond) throw new Error(msg);
}

function relayConfig() {
  return `
db = "${relayDbDir}/"

relay {
  bind = "127.0.0.1"
  port = ${relayPort}
  nofiles = 0
  autoPingSeconds = 0
  maxSubsPerConnection = ${maxSubs}

  numThreads {
    ingester = 1
    reqWorker = 1
    reqMonitor = 1
    negentropy = 1
  }
}
`;
}

function isClosedFor(msg, subId) {
  return msg[0] === "CLOSED" && msg[1] === subId;
}

function closedReasonLooksLimited(msg) {
  return String(msg[2] ?? "").includes("too many concurrent");
}

async function waitForEose(client, subId) {
  await client.waitFor((m) => m[0] === "EOSE" && m[1] === subId, 4_000);
}

async function expectClosedOverLimit(client, subId) {
  const closed = await client.waitFor((m) => isClosedFor(m, subId), 4_000);
  expect(
    closedReasonLooksLimited(closed),
    `subscription over maxSubsPerConnection must CLOSED ${subId}, got ${JSON.stringify(closed)}`,
  );
}

async function testReqOverLimitGetsClosed({ client }) {
  client.send(["REQ", "s1", { kinds: [1] }]);
  await waitForEose(client, "s1");
  client.send(["REQ", "s2", { kinds: [1] }]);
  await waitForEose(client, "s2");

  // Live REQs sit in the monitor after EOSE. Waiting lets that registration
  // finish so the next REQ is refused on the post-EOSE limit path.
  await delay(200);

  client.send(["REQ", "s3", { kinds: [1] }]);
  await expectClosedOverLimit(client, "s3");
  pass("testReqOverLimitGetsClosed");
}

async function testReplacementReqStillAccepted({ client }) {
  client.send(["REQ", "s1", { kinds: [1], limit: 1 }]);
  await waitForEose(client, "s1");
  pass("testReplacementReqStillAccepted");
}

async function testFreshConnReqOverLimitGetsClosed({ wsUrl }) {
  const ws = await openWebSocket(wsUrl);
  const client = new WsClient(ws);

  try {
    client.send(["REQ", "b1", { kinds: [1] }]);
    await waitForEose(client, "b1");
    client.send(["REQ", "b2", { kinds: [1] }]);
    await waitForEose(client, "b2");
    await delay(200);

    client.send(["REQ", "b3", { kinds: [1] }]);
    await expectClosedOverLimit(client, "b3");
    pass("testFreshConnReqOverLimitGetsClosed");
  } finally {
    await client.close();
  }
}

async function main() {
  console.log("* subscription limit CLOSED tests");

  cleanDb(relayDbDir);
  writeConfig(relayConfig(), relayCfgPath);

  await runRelaySuite({
    relayConfigPath: relayCfgPath,
    relayPort: relayPort,
    relayDbPath: relayDbDir,
    tests: async ({ wsUrl, client }) => {
      await testReqOverLimitGetsClosed({ client });
      await testReplacementReqStillAccepted({ client });
      await testFreshConnReqOverLimitGetsClosed({ wsUrl });
    },
  });

  console.log("All subscription limit tests passed!");
}

main().catch((err) => {
  console.error(err && err.stack ? err.stack : String(err));
  process.exit(1);
});
