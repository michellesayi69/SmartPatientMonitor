const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const htmlPath = path.join(__dirname, "..", "index.html");
const html = fs.readFileSync(htmlPath, "utf8");
const match = html.match(/<script>\s*([\s\S]*?)\s*<\/script>/);

assert.ok(match, "dashboard must contain an inline application script");

const elements = {};
for (const id of ["hr", "spo2", "temp", "status"]) {
  const classes = new Set();
  elements[id] = {
    textContent: "",
    className: "",
    classList: {
      toggle(name, enabled) {
        if (enabled) classes.add(name);
        else classes.delete(name);
      },
      contains(name) {
        return classes.has(name);
      }
    },
    _classes: classes
  };
}

const handlers = {};
let subscribedTopics = null;
let connectionOptions = null;
const client = {
  on(eventName, handler) {
    handlers[eventName] = handler;
  },
  subscribe(topics, callback) {
    subscribedTopics = topics;
    if (callback) callback(null, []);
  }
};

const mqtt = {
  connect(_url, options) {
    connectionOptions = options;
    return client;
  }
};

const document = {
  getElementById(id) {
    assert.ok(elements[id], `unexpected DOM element requested: ${id}`);
    return elements[id];
  }
};

vm.runInNewContext(match[1], {
  mqtt,
  document,
  console: { error() {} }
}, { filename: "dashboard-inline.js" });

assert.equal(connectionOptions.reconnectPeriod, 3000);
assert.equal(connectionOptions.connectTimeout, 10000);

handlers.connect();
assert.deepEqual(Array.from(subscribedTopics), ["patient/sensor", "patient/alert"]);

function sendSensor(data) {
  handlers.message("patient/sensor", {
    toString: () => JSON.stringify(data)
  });
}

function sendAlert(payload) {
  handlers.message("patient/alert", {
    toString: () => payload
  });
}

sendSensor({ hr: 75, spo2: 98, temp: 36.8 });
assert.equal(elements.hr.textContent, "75");
assert.equal(elements.spo2.textContent, "98");
assert.equal(elements.temp.textContent, "36.8");
assert.match(elements.status.textContent, /No demo threshold exceeded/);
assert.equal(elements.status.className, "status-banner normal");

sendSensor({ hr: 125, spo2: 98, temp: 37.1 });
assert.equal(elements.status.className, "status-banner critical");
assert.equal(elements.hr.classList.contains("heartbeat-active"), true);

sendSensor({ hr: 80, spo2: 98, temp: 36.9 });
assert.equal(elements.status.className, "status-banner normal");
assert.equal(elements.hr.classList.contains("heartbeat-active"), false);

sendSensor({ hr: 80, spo2: 91, temp: 36.9 });
assert.equal(elements.status.className, "status-banner critical");

sendAlert("ALARM_ON");
assert.equal(elements.status.className, "status-banner warning");
sendAlert("ALARM_OFF");
assert.equal(elements.status.className, "status-banner normal");
sendAlert("CRITICAL");
assert.equal(elements.status.className, "status-banner critical");

handlers.message("patient/sensor", { toString: () => "not-json" });
assert.equal(elements.status.className, "status-banner error");

sendSensor({ hr: "invalid", spo2: 98, temp: 36.9 });
assert.equal(elements.status.className, "status-banner error");

for (const malformed of [
  null,
  [],
  {},
  { hr: 75, spo2: 98 },
  { hr: null, spo2: 98, temp: 36.9 },
  { hr: "75", spo2: 98, temp: 36.9 }
]) {
  handlers.message("patient/sensor", {
    toString: () => JSON.stringify(malformed)
  });
  assert.equal(elements.status.className, "status-banner error");
}

handlers.reconnect();
assert.equal(elements.status.className, "status-banner warning");
handlers.offline();
assert.equal(elements.status.className, "status-banner error");
handlers.close();
assert.equal(elements.status.className, "status-banner error");
handlers.error(new Error("test"));
assert.equal(elements.status.className, "status-banner error");

console.log("Dashboard tests passed: MQTT subscription, telemetry rendering, threshold alerts, recovery, manual alarm messages, malformed payloads, and connection states.");
