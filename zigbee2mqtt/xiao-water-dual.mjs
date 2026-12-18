import {access, presets as e} from "zigbee-herdsman-converters/lib/exposes";
import {deviceAddCustomCluster} from "zigbee-herdsman-converters/lib/modernExtend";
import {Zcl} from "zigbee-herdsman";

const endpoints = {cold: 1, hot: 2, device: 3};
const meters = ["cold", "hot"];
const water = "diyWaterMeter";
const shared = "diyWaterDevice";
const {UINT16, UINT32} = Zcl.DataType;
const firmwareUpdateTemplate = `
{% set update = value_json.get('update') if value_json is mapping else none %}
{
{% if update is mapping %}
    {% for field in ['installed_version', 'latest_version'] %}
        {% set version = update.get(field) %}
        {% if version is integer and 0 <= version <= 4294967295 %}
            {% set release = '%d.%d.%d' | format(version // 16777216, version // 65536 % 256, version // 256 % 256) %}
            {% set build = version % 256 %}
            "{{ field }}": "{{ release }}{{ '+' ~ build if build else '' }}",
        {% endif %}
    {% endfor %}
    "update_percentage": {{ update.get('progress') | tojson }},
    "in_progress": {{ (update.get('state') == 'updating') | tojson }}
{% endif %}
}`.trim();

const waterCluster = {
    name: water, ID: 0xfc10,
    attributes: {
        lastLitres: {name: "lastLitres", ID: 0, type: UINT32},
        revision: {name: "revision", ID: 1, type: UINT32},
        pulses: {name: "pulses", ID: 2, type: UINT32},
    },
    commands: {
        calibrate: {name: "calibrate", ID: 0, parameters: [
            {name: "litres", type: UINT32}, {name: "revision", type: UINT32},
        ]},
    },
    commandsResponse: {},
};
const settings = [
    {key: "litres_per_cycle", attribute: "litresPerCycle", command: "setLitresPerCycle", unit: "L", maximum: 65535,
        description: "Litres per complete closed–open–closed cycle on either meter"},
    ...meters.map(name => ({
        key: `closed_cycle_${name}`, endpoint: name, converterKey: "closed_cycle", attribute: `${name}ClosedPercent`,
        command: name === "cold" ? "setColdClosedPercent" : "setHotClosedPercent",
        unit: "%", minimum: 0, maximum: 100,
        description: `Percentage of the ${name} cycle volume delivered while its contact is closed. Used for session estimates on the display.`,
    })),
    {key: "session_timeout", attribute: "sessionTimeoutSeconds", command: "setSessionTimeoutSeconds", unit: "s", maximum: 600,
        description: "Seconds without a hot or cold edge before the session ends"},
];

const deviceCluster = {
    name: shared, ID: 0xfc11,
    attributes: {
        lastTotal: {name: "lastTotal", ID: 0, type: UINT32},
        batteryCentivolts: {name: "batteryCentivolts", ID: 1, type: UINT16},
        litresPerCycle: {name: "litresPerCycle", ID: 4, type: UINT16},
        coldClosedPercent: {name: "coldClosedPercent", ID: 5, type: UINT16},
        hotClosedPercent: {name: "hotClosedPercent", ID: 6, type: UINT16},
        sessionTimeoutSeconds: {name: "sessionTimeoutSeconds", ID: 7, type: UINT32},
    },
    commands: {
        setLitresPerCycle: {name: "setLitresPerCycle", ID: 4, parameters: [{name: "value", type: UINT16}]},
        setColdClosedPercent: {name: "setColdClosedPercent", ID: 5, parameters: [{name: "value", type: UINT16}]},
        setHotClosedPercent: {name: "setHotClosedPercent", ID: 6, parameters: [{name: "value", type: UINT16}]},
        setSessionTimeoutSeconds: {name: "setSessionTimeoutSeconds", ID: 7, parameters: [{name: "value", type: UINT32}]},
        setLocalTime: {name: "setLocalTime", ID: 1, parameters: [{name: "seconds", type: UINT32}]},
    },
    commandsResponse: {},
};

function meterName(endpoint) {
    return meters.find(name => endpoints[name] === endpoint.ID);
}

// Zephyr's default LiPo curve used by battery_percent() in src/status.c, in mV at 10% intervals.
const batteryCurve = [2502, 3146, 3372, 3449, 3532, 3602, 3680, 3764, 3842, 3936, 4032];

function batteryPercent(mv) {
    if (mv <= batteryCurve[0]) return 0;
    for (let i = 1; i < batteryCurve.length; i++) {
        const low = batteryCurve[i - 1];
        const high = batteryCurve[i];
        if (mv <= high) return (i - 1) * 10 + Math.round((mv - low) * 10 / (high - low));
    }
    return 100;
}

// Home Assistant gets the build ID from discovery, which can run before the meter finishes an update.
const discoveredBuilds = new WeakMap();

function refreshDiscovery(meta) {
    const {device} = meta;
    if (discoveredBuilds.has(device) && discoveredBuilds.get(device) === device.softwareBuildID) return;
    discoveredBuilds.set(device, device.softwareBuildID);
    meta.deviceExposesChanged();
}

function withDiscovery(converter) {
    return {
        ...converter,
        convert(model, message, publish, options, meta) {
            refreshDiscovery(meta);
            return converter.convert(model, message, publish, options, meta);
        },
    };
}

const fromZigbee = [
    {
        cluster: "seMetering", type: ["attributeReport", "readResponse"],
        convert: (_model, msg) => {
            const meter = meterName(msg.endpoint);
            const litres = msg.data.currentSummDelivered;
            if (meter && Number.isSafeInteger(litres)) {
                return {[`water_consumed_${meter}`]: litres === 0xffffffffffff ? null : litres / 1000};
            }
        },
    },
    {
        cluster: water, type: ["attributeReport", "readResponse"],
        convert: (_model, msg) => {
            const meter = meterName(msg.endpoint);
            if (!meter) return;
            const state = {};
            if ("lastLitres" in msg.data) state[`last_${meter}`] = msg.data.lastLitres === 0xffffffff ? null : msg.data.lastLitres;
            if ("pulses" in msg.data) state[`${meter}_pulses`] = msg.data.pulses;
            return state;
        },
    },
    {
        cluster: shared, type: ["attributeReport", "readResponse"],
        convert: (_model, msg) => {
            if (msg.endpoint.ID !== endpoints.device) return;
            const state = {};
            for (const {key, attribute} of settings) {
                if (attribute in msg.data) state[key] = msg.data[attribute];
            }
            if ("lastTotal" in msg.data) state.last_total = msg.data.lastTotal === 0xffffffff ? null : msg.data.lastTotal;
            if ("batteryCentivolts" in msg.data) {
                const cv = msg.data.batteryCentivolts;
                const valid = Number.isInteger(cv) && cv > 0 && cv < 0xffff;
                state.battery_voltage = valid ? cv / 100 : null;
                state.battery = valid ? batteryPercent(cv * 10) : null;
            }
            return state;
        },
    },
];

const reportingPlan = [
    ...meters.flatMap(name => [
        [endpoints[name], "seMetering", {currentSummDelivered: 1}],
        [endpoints[name], water, {lastLitres: 1, pulses: 1}],
    ]),
    [endpoints.device, shared, {lastTotal: 1, batteryCentivolts: 1}],
];

function registerClusters(device) {
    device.addCustomCluster(water, waterCluster);
    device.addCustomCluster(shared, deviceCluster);
}

async function readState(device) {
    for (const [id, cluster, attributes] of reportingPlan) {
        await device.getEndpoint(id).read(cluster, Object.keys(attributes));
    }
    await device.getEndpoint(endpoints.device).read(shared, settings.map(setting => setting.attribute));
}

export default {
    zigbeeModel: ["XIAO-WaterDual"],
    model: "XIAO-WaterDual", vendor: "DIY", description: "Dual water meter with e-paper display",
    ota: true,
    meta: {
        overrideHaDiscoveryPayload(payload) {
            if (payload.device_class === "firmware" && payload.payload_install) {
                payload.value_template = firmwareUpdateTemplate;
            }
        },
    },
    extend: [deviceAddCustomCluster(water, waterCluster), deviceAddCustomCluster(shared, deviceCluster)],
    endpoint: () => endpoints,
    exposes: [
        ...settings.map(({key, unit, description, minimum = 1, maximum}) => e.numeric(key, access.ALL).withUnit(unit)
            .withValueMin(minimum).withValueMax(maximum).withValueStep(1).withCategory("config").withDescription(description)),
        ...meters.map(name => e.numeric("water_consumed", access.STATE_GET)
            .withUnit("m³").withEndpoint(name).withDescription(`Absolute ${name} water meter reading`)),
        ...meters.map(name => e.numeric("calibrate", access.STATE_SET).withEndpoint(name)
            .withCategory("config").withUnit("m³").withValueMin(0)
            .withValueStep(0.001).withDescription(`Set the ${name} dial reading and reset its pulse count to zero`)),
        ...meters.map(name => e.numeric(`${name}_pulses`, access.STATE_GET)
            .withDescription(`Completed cycles since calibration or the firmware upgrade`)),
        ...meters.map(name => e.numeric("last", access.STATE_GET).withEndpoint(name)
            .withLabel("Session consumption").withUnit("L")),
        e.numeric("last_total", access.STATE_GET).withLabel("Total session consumption").withUnit("L"),
        e.battery().withAccess(access.STATE_GET).withDescription("Remaining charge estimated from the LiPo voltage"),
        e.numeric("battery_voltage", access.STATE_GET).withUnit("V").withValueStep(0.01),
    ],
    fromZigbee: [...fromZigbee.map(withDiscovery), {
        cluster: "genBasic", type: ["attributeReport", "readResponse"],
        convert: (_model, msg, _publish, _options, meta) => {
            if (msg.endpoint.ID === endpoints.device && "swBuildId" in msg.data) refreshDiscovery(meta);
        },
    }],
    toZigbee: [...settings.map(({key, endpoint, converterKey = key, attribute, command, minimum = 1, maximum}) => ({
        key: [converterKey], endpoints: endpoint ? [endpoint] : undefined,
        convertGet: async (_ep, _key, meta) => meta.device.getEndpoint(endpoints.device).read(shared, [attribute]),
        convertSet: async (_ep, _key, value, meta) => {
            if (!Number.isInteger(value) || value < minimum || value > maximum) {
                throw new Error(`Enter a whole number from ${minimum} to ${maximum}.`);
            }
            const ep = meta.device.getEndpoint(endpoints.device);
            await ep.command(shared, command, {value}, {disableDefaultResponse: false});
            const response = await ep.read(shared, [attribute]);
            return {state: {[converterKey]: response[attribute]}};
        },
    })), {
        key: ["water_consumed"], endpoints: meters,
        convertGet: async ep => ep.read("seMetering", ["currentSummDelivered"]),
    }, {
        key: ["last"], endpoints: meters,
        convertGet: async ep => ep.read(water, ["lastLitres"]),
    }, {
        key: ["calibrate"], endpoints: meters,
        convertSet: async (ep, key, value) => {
            const amount = Number(value);
            const litres = Math.round(amount * 1000);
            if (value === "" || !Number.isFinite(amount) || litres < 0 || litres > 0xffffffff ||
                Math.abs(amount * 1000 - litres) > 0.00001) {
                throw new Error("Enter a nonnegative reading in m³ with up to three decimal places.");
            }
            const {revision} = await ep.read(water, ["revision"]);
            await ep.command(water, "calibrate", {litres, revision: revision + 1}, {disableDefaultResponse: false});
            await ep.read("seMetering", ["currentSummDelivered"]);
            return {state: {[key]: amount}};
        },
    }, ...meters.map(name => ({
        key: [`${name}_pulses`],
        convertGet: async (_ep, _key, meta) => meta.device.getEndpoint(endpoints[name]).read(water, ["pulses"]),
    })), {
        key: ["last_total"],
        convertGet: async (_ep, _key, meta) => meta.device.getEndpoint(endpoints.device).read(shared, ["lastTotal"]),
    }, {
        key: ["battery", "battery_voltage"],
        convertGet: async (_ep, _key, meta) => meta.device.getEndpoint(endpoints.device).read(shared, ["batteryCentivolts"]),
    }, {
        // Home Assistant automations can set the clock over MQTT without a dashboard control.
        key: ["local_time"],
        convertSet: async (_ep, _key, seconds, meta) => {
            if (!Number.isInteger(seconds) || seconds < 0 || seconds >= 0xffffffff) throw new Error("Invalid local time");
            await meta.device.getEndpoint(endpoints.device).command(shared, "setLocalTime", {seconds}, {disableDefaultResponse: false});
        },
    }],
    onEvent: async event => {
        if (event.type === "deviceInterview" && event.data.status === "successful") {
            refreshDiscovery(event.data);
            return;
        }
        if (!["deviceAnnounce", "start"].includes(event.type)) return;
        const device = event.data.device;
        if (!device.getEndpoint(endpoints.device)?.supportsInputCluster("genPowerCfg")) return;
        registerClusters(device);
        await readState(device);
    },
    configure: async (device, coordinator) => {
        registerClusters(device);
        for (const [id, cluster, attributes] of reportingPlan) {
            const ep = device.getEndpoint(id);
            await ep.bind(cluster, coordinator);
            await ep.configureReporting(cluster, Object.entries(attributes).map(([attribute, reportableChange]) =>
                ({attribute, minimumReportInterval: 0, maximumReportInterval: 3600, reportableChange})));
        }
        await readState(device);
    },
};
