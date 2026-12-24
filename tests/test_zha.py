"""Offline checks with real zigpy clusters and the ZHA discovery pipeline."""
import asyncio
from pathlib import Path
from unittest.mock import AsyncMock, MagicMock, patch

import zhaquirks
from zha.const import STATE_CHANGED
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
    gateway.async_create_background_task.side_effect = asyncio.create_task
    basic = raw.endpoints[3].in_clusters[0]
    basic.read_attributes_raw = AsyncMock(return_value=read_response(basic, 0x4000, "1.0.12"))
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

    installed = entity("3-sw_build_id")
    assert installed.fallback_name == "Installed firmware"
    assert installed.entity_category == "diagnostic"
    assert configs[3, 0, True].attributes["sw_build_id"].read_on_startup
    await installed._refresh_task
    basic.read_attributes_raw.assert_awaited_once()
    assert installed.native_value == "1.0.12"

    settings = raw.endpoints[3].in_clusters[0xFC11]
    for ep in (1, 2):
        clusters = raw.endpoints[ep].in_clusters
        metering, dial = clusters[0x702], clusters[0xFC10]
        total = entity(f"{ep}-current_summ_delivered")
        initial = entity(f"{ep}-initial")
        side = "Cold" if ep == 1 else "Hot"
        assert initial.fallback_name == f"{side} water initial"
        assert initial.native_unit_of_measurement == "m³" and initial.state_class is None
        assert entity(f"{ep}-pulses").fallback_name == f"{side} water pulses"
        assert initial.native_value is None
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

    # Each dial has its own total and pulse count. Both share the cycle size.
    for ep, litres, pulses in ((1, 10810, 271), (2, 8660, 189)):
        clusters = raw.endpoints[ep].in_clusters
        report(clusters[0x702], "0000 25 " + litres.to_bytes(6, "little").hex())
        report(clusters[0xFC10], "0200 23 " + pulses.to_bytes(4, "little").hex())
        assert entity(f"{ep}-initial").native_value is None
    cold, hot = entity("1-initial"), entity("2-initial")
    readings = []
    cold.on_event(STATE_CHANGED, lambda event: readings.append(cold.native_value))
    report(settings, "0400 21 0a00")
    assert (cold.native_value, hot.native_value) == (8.100, 6.770)
    assert entity("1-current_summ_delivered").native_value == 10.810
    assert entity("2-current_summ_delivered").native_value == 8.660
    cold_clusters = raw.endpoints[1].in_clusters
    report(cold_clusters[0xFC10], "0200 23 10010000")
    report(cold_clusters[0x702], "0000 25 442a00000000")
    await asyncio.sleep(1.05)
    assert readings == [8.100] and hot.native_value == 6.770
    report(settings, "0400 21 0500")
    assert cold.native_value == 9.460
    report(cold_clusters[0xFC10], "0200 23 ffffffff")
    assert cold.native_value is None
    report(cold_clusters[0xFC10], "0200 23 00000000")
    assert cold.native_value == 10.820
    report(cold_clusters[0x702], "0000 25 ffffffffffff")
    assert cold.native_value is None
    await cold.on_remove()
    assert cold._pending is None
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


def read_response(cluster, attr_id, value):
    attr = cluster.find_attribute(attr_id)
    record = f.ReadAttributeRecord(
        attrid=attr_id,
        status=f.Status.SUCCESS,
        value=f.TypeValue(type=attr.zcl_type, value=attr.type(value)),
    )
    return [[record]]


async def check_firmware(stale_on_startup):
    gateway = MagicMock()
    gateway.async_create_background_task.side_effect = asyncio.create_task
    raw = resolve(gateway, "XIAO-WaterDual", True)
    basic = raw.endpoints[3].in_clusters[0]
    ota = raw.endpoints[4].out_clusters[25]
    basic.update_attribute(0x4000, "1.0.11")
    ota.update_attribute(2, 0x01000C00 if stale_on_startup else 0x01000B00)
    basic.read_attributes_raw = AsyncMock(return_value=read_response(basic, 0x4000, "1.0.12"))
    dev = BaseDevice.new(raw, gateway)
    await dev.async_initialize(from_cache=True)
    (installed,) = (
        e for e in dev.platform_entities.values() if e.fallback_name == "Installed firmware"
    )
    assert installed.unique_id == f"{raw.ieee}-3-sw_build_id"
    versions = []
    installed.on_event(STATE_CHANGED, lambda event: versions.append(installed.native_value))
    if not stale_on_startup:
        # An available/downloaded image does not mean the sensor has booted it.
        ota.update_attribute(4, 0x01000C00)
        ota.update_attribute(2, 0x01000B00)
        ota.update_attribute(2, None)
        await asyncio.sleep(0)
        basic.read_attributes_raw.assert_not_awaited()
        assert installed.native_value == "1.0.11"
        # Reproduce zigpy's post-OTA read followed by a duplicate device query.
        ota.read_attributes_raw = AsyncMock(return_value=read_response(ota, 2, 0x01000C00))
        await ota.read_attributes(["current_file_version"], allow_cache=False)
        ota.update_attribute(2, 0x01000C00)
    await asyncio.sleep(0)
    basic.read_attributes_raw.assert_awaited_once()
    assert installed.native_value == "1.0.12"
    assert versions == ["1.0.12"]
    ota.update_attribute(2, 0x01000C00)
    await asyncio.sleep(0)
    basic.read_attributes_raw.assert_awaited_once()

    # Keep the last confirmed value while the sensor is still rebooting.
    basic.read_attributes_raw.side_effect = [
        TimeoutError(), read_response(basic, 0x4000, "1.0.13+1")
    ]
    with patch("asyncio.sleep", new_callable=AsyncMock) as delay:
        ota.update_attribute(2, 0x01000D01)
        await installed._refresh_task
        delay.assert_awaited_once_with(15)
    assert installed.native_value == "1.0.13+1"
    assert basic.read_attributes_raw.await_count == 3

    # Two missed reads leave the previous version intact. A later query can retry.
    basic.read_attributes_raw.side_effect = TimeoutError()
    with patch("asyncio.sleep", new_callable=AsyncMock) as delay:
        ota.update_attribute(2, 0x01000C00)
        await installed._refresh_task
        delay.assert_awaited_once_with(15)
    assert basic.read_attributes_raw.await_count == 5
    assert installed.native_value == "1.0.13+1"
    basic.read_attributes_raw.side_effect = None
    ota.update_attribute(2, 0x01000C00)
    await installed._refresh_task
    assert versions == ["1.0.12", "1.0.13+1", "1.0.12"]

    # Cancel an outstanding retry and unsubscribe when ZHA removes the entity.
    basic.read_attributes_raw.side_effect = TimeoutError()
    ota.update_attribute(2, 0x01000E00)
    await asyncio.sleep(0)
    await installed.on_remove()
    assert installed._refresh_task.cancelled()
    ota.update_attribute(2, 0x01000B00)
    await asyncio.sleep(0)
    assert basic.read_attributes_raw.await_count == 7


async def main():
    zhaquirks.setup(str(Path(__file__).resolve().parents[1] / "zha"))
    assert not hasattr(resolve(MagicMock(), "Other", False).endpoints[1], "water_dial")
    await check(False)
    await check(True)
    await check_firmware(stale_on_startup=False)
    await check_firmware(stale_on_startup=True)
    print("PASS installed firmware diagnostic, OTA cache refresh, retry and cleanup")


if __name__ == "__main__":
    asyncio.run(main())
