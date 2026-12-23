"""Offline checks with real zigpy clusters and the ZHA discovery pipeline."""
import asyncio
from pathlib import Path
from unittest.mock import AsyncMock, MagicMock

import zhaquirks
from zha.exceptions import ZHAException
from zha.quirks import DEVICE_REGISTRY
from zha.zigbee.cluster_config import aggregate_cluster_configs
from zha.zigbee.device import BaseDevice
from zigpy.device import ZigbeeDevice
from zigpy.types import EUI64
from zigpy.zcl import foundation as f
from zigpy.zdo.types import LogicalType, MACCapabilityFlags, NodeDescriptor


def resolve(gateway, model, ota):
    app = gateway.application_controller
    app.ota.check_cluster_for_ota = AsyncMock()
    device = ZigbeeDevice(app, EUI64.convert("00:11:22:33:44:55:66:77"), 0x1234)
    device.manufacturer = "DIY"
    device.model = model
    device.node_desc = NodeDescriptor(
        logical_type=LogicalType.EndDevice,
        mac_capability_flags=MACCapabilityFlags.AllocateAddress,
        manufacturer_code=0xFFF1,
    )
    endpoints = [(1, 0x53, [0x702, 0xFC10], []), (2, 0x53, [0x702, 0xFC10], []),
                 (3, 12, [0, 1, 0xFC11], [10])]
    if ota:
        endpoints.append((4, 0xFFF0, [0], [25]))
    for num, device_type, servers, clients in endpoints:
        ep = device.add_endpoint(num)
        ep.profile_id = 0x104
        ep.device_type = device_type
        for cid in servers:
            ep.add_input_cluster(cid)
        for cid in clients:
            ep.add_output_cluster(cid)
    return DEVICE_REGISTRY.resolve(device)


async def check(ota):
    gateway = MagicMock()
    raw = resolve(gateway, "XIAO-WaterDual", ota)
    dev = BaseDevice.new(raw, gateway)
    dev._discover_new_entities()
    configs = aggregate_cluster_configs(dev._discovered_entities)
    await dev._add_pending_entities(emit_event=False)
    entities = list(dev.platform_entities.values())
    assert len({e.unique_id for e in entities}) == len(entities)
    assert sum(e.device_class == "water" for e in entities) == 2
    assert sum(e.device_class == "battery" for e in entities) == 1
    assert any(e.device_class == "firmware" for e in entities) == ota

    def entity(suffix):
        match, = [e for e in entities if e.unique_id.endswith("-" + suffix)]
        return match

    def report(cluster, payload):
        data = bytes.fromhex("18 01 0a " + payload)
        cluster.handle_message(*cluster.deserialize(data))

    def capture(cluster):
        cluster.endpoint.request = AsyncMock(return_value=f.GENERAL_COMMANDS[
            f.GeneralCommand.Default_Response
        ].schema(command_id=0, status=f.Status.SUCCESS))
        return cluster.endpoint.request

    for ep in (1, 2):
        clusters = raw.endpoints[ep].in_clusters
        metering, dial = clusters[0x702], clusters[0xFC10]
        total = entity(f"{ep}-current_summ_delivered")
        assert total.native_unit_of_measurement == "m³" and total.state_class == "total_increasing"
        report(metering, "0000 25 ffffffffffff")
        assert total.native_value is None
        report(metering, "0000 25 393000000000")
        assert total.native_value == 12.345
        report(dial, "0000 23 ffffffff 0200 23 02000000")
        assert entity(f"{ep}-session_litres").native_value is None
        assert entity(f"{ep}-pulses").native_value == 2
        report(dial, "0000 23 0a000000")
        assert entity(f"{ep}-session_litres").native_value == 10
        summation = configs[ep, 0x702, True].attributes["current_summ_delivered"]
        assert summation.reporting and summation.read_on_startup
        cfg = configs[ep, 0xFC10, True]
        assert cfg.bind and all(a.read_on_startup for a in cfg.attributes.values())
        assert all(cfg.attributes[name].reporting for name in ("session_litres", "pulses"))
        dial._configure_reporting = AsyncMock(return_value=[[
            f.ConfigureReportingResponseRecord(status=f.Status.SUCCESS)
        ]])
        await dial.configure_reporting_multiple({
            dial.find_attribute(name): attr.reporting for name, attr in cfg.attributes.items() if attr.reporting
        })
        assert dial._configure_reporting.await_args.kwargs["manufacturer"] is None
        calibration = entity(f"{ep}-calibrate")
        assert calibration.native_value == 12.345
        request = capture(dial)
        dial.read_attributes = AsyncMock(return_value=({"revision": 8}, {}))
        metering.read_attributes = AsyncMock(return_value=({"current_summ_delivered": 12345}, {}))
        await calibration.async_set_native_value(12.345)
        payload = request.await_args.kwargs["data"]
        assert payload[0] == 1 and payload[2:] == bytes.fromhex("00 39300000 09000000")
        dial.read_attributes.return_value = ({}, {})
        try:
            await calibration.async_set_native_value(1)
        except ZHAException:
            pass
        else:
            raise AssertionError("Calibration accepted without a revision")
        assert request.await_count == 1

    settings = raw.endpoints[3].in_clusters[0xFC11]
    device_cfg = configs[3, 0xFC11, True]
    assert device_cfg.bind and all(a.read_on_startup for a in device_cfg.attributes.values())
    assert device_cfg.attributes["tx_power"].reporting
    power = entity("3-tx_power")
    assert (power.native_min_value, power.native_max_value, power.native_step) == (-8, 8, 4)
    assert power.native_unit_of_measurement == "dBm"
    report(settings, "0800 28 fc")
    assert power.native_value == -4
    settings._write_attributes = AsyncMock(return_value=[[
        f.WriteAttributesStatusRecord(status=f.Status.SUCCESS)
    ]])
    for level in (-8, -4, 0, 4, 8):
        await power.async_set_native_value(level)
        call = settings._write_attributes.await_args
        assert call.kwargs["manufacturer"] is None
        record, = call.args[0]
        assert record.serialize() == bytes((8, 0, 0x28, level & 0xFF))
    assert all(device_cfg.attributes[name].reporting for name in ("centivolts", "session_total"))
    report(settings, "0000 23 1e000000 0100 21 7701")
    assert entity("3-session_total").native_value == 30
    assert entity("3-voltage").native_value == 3.75
    assert entity("3-battery").native_value == 68
    report(settings, "0100 21 ffff")
    assert entity("3-voltage").native_value is None and entity("3-battery").native_value is None
    for cmd, name, low, high in ((4, "litres_per_cycle", 1, 65535), (5, "cold_closed", 0, 100),
                                 (6, "hot_closed", 0, 100), (7, "session_timeout", 1, 600)):
        number = entity(f"3-{name}")
        assert configs[3, 0xFC11, True].attributes[name].read_on_startup
        request = capture(settings)
        for value in (low, high):
            settings.read_attributes = AsyncMock(return_value=({name: value}, {}))
            await number.async_set_native_value(value)
            data = request.await_args.kwargs["data"]
            assert data[0] == 1 and data[2] == cmd
            assert data[3:] == value.to_bytes(4 if cmd == 7 else 2, "little")
        for value in (low-1, low+0.5, high+1):
            try:
                await number.async_set_native_value(value)
            except ValueError:
                continue
            raise AssertionError("Out-of-range setting accepted")
        assert request.await_count == 2
    print(f"PASS ZHA discovery, reporting, units, calibration and settings, OTA={ota}")


async def main():
    zhaquirks.setup(str(Path(__file__).resolve().parents[1] / "zha"))
    assert not hasattr(resolve(MagicMock(), "Other", False).endpoints[1], "water_dial")
    await check(False)
    await check(True)


if __name__ == "__main__":
    asyncio.run(main())
