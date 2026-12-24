"""ZHA v2 support for the DIY dual water meter, including both firmware variants."""

import asyncio

from zha.application.platforms import AttrConfig, ClusterConfig
from zha.application.platforms.number import NumberConfigurationEntity
from zha.application.platforms.sensor import Sensor, SmartEnergyMetering
from zha.exceptions import ZHAException
from zhaquirks.builder import (
    EntityFilter, EntityType, QuirkBuilder, SensorDeviceClass, SensorStateClass,
)
from zhaquirks.clusters import CustomCluster
import zigpy.types as t
from zigpy.zcl import (
    AttributeReadEvent, AttributeReportedEvent, AttributeUpdatedEvent,
    ReportingConfig, foundation as f,
)
from zigpy.zcl.clusters.general import Basic, Ota
from zigpy.zcl.clusters.smartenergy import Metering


class InstalledFirmware(Sensor):
    """Show the running build from endpoint 3, including after an OTA update."""

    _attribute_name = Basic.AttributeDefs.sw_build_id.name
    _server_cluster_config = {
        Basic.cluster_id: ClusterConfig(
            attributes={Basic.AttributeDefs.sw_build_id: AttrConfig(read_on_startup=True)}
        )
    }

    def on_add(self) -> None:
        super().on_add()
        self._refresh_task = None
        self._expected = None
        # The USB-only firmware has no OTA client.
        endpoint = self.device.device.endpoints.get(4)
        ota = endpoint.out_clusters.get(Ota.cluster_id) if endpoint else None
        if ota is not None:
            for event in (AttributeReadEvent, AttributeReportedEvent, AttributeUpdatedEvent):
                self._on_remove_callbacks.append(ota.on_event(event.event_type, self._ota_changed))
            self._check_version(ota.get(Ota.AttributeDefs.current_file_version.id))
        # ZHA may initialize entirely from cache when installing the quirk.
        if not self.native_value:
            self._request_refresh()

    def _ota_changed(self, event) -> None:
        if event.attribute_id == Ota.AttributeDefs.current_file_version.id:
            self._check_version(event.value)

    def _check_version(self, version: int | None) -> None:
        if version is None or version == 0xFFFFFFFF:
            return
        # ota/build.py packs these four bytes. Only Basic supplies the displayed value.
        major, minor, patch, tweak = version.to_bytes(4, "big")
        self._expected = f"{major}.{minor}.{patch}" + (f"+{tweak}" if tweak else "")
        if self.native_value != self._expected:
            self._request_refresh()

    def _request_refresh(self) -> None:
        if self._refresh_task is not None and not self._refresh_task.done():
            return
        task = self.device.gateway.async_create_background_task(
            self._refresh_build(), name=f"Refresh {self.unique_id}"
        )
        self._refresh_task = task
        self._tracked_tasks.append(task)
        task.add_done_callback(self._tracked_tasks.remove)

    def _needs_refresh(self) -> bool:
        return not self.native_value or (
            self._expected is not None and self.native_value != self._expected
        )

    async def _refresh_build(self) -> None:
        if self._needs_refresh():
            await self.async_update()
        if not self._needs_refresh():
            return
        # Give the sleepy meter one more chance after a reboot.
        await asyncio.sleep(15)
        if self._needs_refresh():
            await self.async_update()


class Dial(CustomCluster):
    cluster_id = 0xFC10
    ep_attribute = "water_dial"

    class AttributeDefs(f.BaseAttributeDefs):
        session_litres = f.ZCLAttributeDef(id=0, type=t.uint32_t, access="rp", manufacturer_code=None)
        revision = f.ZCLAttributeDef(id=1, type=t.uint32_t, access="r", manufacturer_code=None)
        pulses = f.ZCLAttributeDef(id=2, type=t.uint32_t, access="rp", manufacturer_code=None)

    class ServerCommandDefs(f.BaseCommandDefs):
        calibrate = f.ZCLCommandDef(
            id=0, schema={"litres": t.uint32_t, "revision": t.uint32_t}, manufacturer_code=None
        )


class Settings(CustomCluster):
    cluster_id = 0xFC11
    ep_attribute = "water_settings"

    class AttributeDefs(f.BaseAttributeDefs):
        session_total = f.ZCLAttributeDef(id=0, type=t.uint32_t, access="rp", manufacturer_code=None)
        centivolts = f.ZCLAttributeDef(id=1, type=t.uint16_t, access="rp", manufacturer_code=None)
        litres_per_cycle = f.ZCLAttributeDef(id=4, type=t.uint16_t, access="r", manufacturer_code=None)
        cold_closed = f.ZCLAttributeDef(id=5, type=t.uint16_t, access="r", manufacturer_code=None)
        hot_closed = f.ZCLAttributeDef(id=6, type=t.uint16_t, access="r", manufacturer_code=None)
        session_timeout = f.ZCLAttributeDef(id=7, type=t.uint32_t, access="r", manufacturer_code=None)
        tx_power = f.ZCLAttributeDef(id=8, type=t.int8s, access="rwp", manufacturer_code=None)

    class ServerCommandDefs(f.BaseCommandDefs):
        set_local_time = f.ZCLCommandDef(id=1, schema={"seconds": t.uint32_t}, manufacturer_code=None)
        set_litres = f.ZCLCommandDef(id=4, schema={"value": t.uint16_t}, manufacturer_code=None)
        set_cold = f.ZCLCommandDef(id=5, schema={"value": t.uint16_t}, manufacturer_code=None)
        set_hot = f.ZCLCommandDef(id=6, schema={"value": t.uint16_t}, manufacturer_code=None)
        set_timeout = f.ZCLCommandDef(id=7, schema={"value": t.uint32_t}, manufacturer_code=None)


async def send(cluster, command_id, *args):
    response = await cluster.command(command_id, *args)
    if getattr(response, "status", None) != f.Status.SUCCESS:
        raise ZHAException(f"Meter rejected command {command_id}: {response}")


class MeterSetting(NumberConfigurationEntity):
    """These attributes are read-only on the wire. The device accepts commands."""

    _server_cluster_config = {
        Settings.cluster_id: ClusterConfig(attributes={
            attr: AttrConfig(read_on_startup=True)
            for attr in Settings.AttributeDefs
        })
    }

    async def async_set_native_value(self, value):
        if not self.native_min_value <= value <= self.native_max_value or int(value) != value:
            raise ValueError("Expected a whole number in the configured range")
        attr = self._cluster.find_attribute(self._attribute_name)
        await send(self._cluster, attr.id, int(value))
        values, _ = await self._cluster.read_attributes([attr.name], allow_cache=False)
        if values.get(attr.name) != value:
            raise ZHAException("Meter setting could not be verified")


class InitialReading(Sensor):
    """Estimate the calibration reading for a meter with a fixed pulse volume."""

    _attribute_name = "current_summ_delivered"
    _attr_suggested_display_precision = 3
    _pending = None

    @property
    def native_value(self):
        total = self._cluster.get(self._attribute_name)
        dial = self._cluster.endpoint.in_clusters[Dial.cluster_id]
        pulses = dial.get("pulses")
        settings = self.device.device.endpoints[3].in_clusters[Settings.cluster_id]
        litres = settings.get("litres_per_cycle")
        if total in (None, 0xFFFFFFFFFFFF) or pulses in (None, 0xFFFFFFFF):
            return None
        if pulses and not litres:
            return None
        initial = int(total) - int(pulses) * int(litres or 0)
        return initial / 1000 if 0 <= initial <= 0xFFFFFFFF else None

    def on_add(self):
        super().on_add()
        dial = self._cluster.endpoint.in_clusters[Dial.cluster_id]
        settings = self.device.device.endpoints[3].in_clusters[Settings.cluster_id]
        for cluster in (dial, settings):
            for event in (AttributeReadEvent, AttributeReportedEvent, AttributeUpdatedEvent):
                self._on_remove_callbacks.append(
                    cluster.on_event(event.event_type, self.handle_attribute_updated)
                )
        self._on_remove_callbacks.append(self._cancel_pending)

    def _cancel_pending(self):
        if self._pending is not None:
            self._pending.cancel()
            self._pending = None

    def handle_attribute_updated(self, event):
        if event.attribute_name not in (self._attribute_name, "pulses", "litres_per_cycle"):
            return
        # Metering and pulse counts arrive in separate frames for the same cycle.
        self._cancel_pending()
        self._pending = asyncio.get_running_loop().call_later(1, self.maybe_emit_state_changed_event)


class Calibration(NumberConfigurationEntity):
    """Use the existing revision protocol so a transport retry is idempotent."""

    _attribute_name = "current_summ_delivered"
    # Builder entities with reporting otherwise wait for the next change or
    # periodic report when Home Assistant starts with an old cache.
    _server_cluster_config = {
        Metering.cluster_id: ClusterConfig(attributes={
            Metering.AttributeDefs.current_summ_delivered: AttrConfig(read_on_startup=True)
        }),
        Dial.cluster_id: ClusterConfig(attributes={
            attr: AttrConfig(read_on_startup=True) for attr in Dial.AttributeDefs
        }),
    }

    @property
    def native_value(self):
        value = self._cluster.get(self._attribute_name)
        return None if value in (None, 0xFFFFFFFFFFFF) else value / 1000

    async def async_set_native_value(self, value):
        if not 0 <= value <= self.native_max_value:
            raise ValueError("Reading outside the 32-bit litre range")
        litres = round(value * 1000)
        if abs(value * 1000 - litres) > 0.00001:
            raise ValueError("Reading must be in whole litres")
        dial = self._cluster.endpoint.in_clusters[Dial.cluster_id]
        values, _ = await dial.read_attributes(["revision"], allow_cache=False)
        if "revision" not in values or values["revision"] >= 0xFFFFFFFF:
            raise ZHAException("Missing or exhausted calibration revision")
        await send(dial, 0, litres, values["revision"] + 1)
        await self.async_update()
        await dial.read_attributes(["pulses", "revision"], allow_cache=False)


def charge(cv):
    # Same ten-percent points in millivolts as the display and converter.
    curve = (2502, 3146, 3372, 3449, 3532, 3602, 3680, 3764, 3842, 3936, 4032)
    mv = int(cv) * 10
    for i, (low, high) in enumerate(zip(curve, curve[1:])):
        if mv <= high:
            return max(0, i * 10 + ((mv - low) * 10 + (high - low) // 2) // (high - low))
    return 100


report = ReportingConfig(0, 3600, 1)
builder = QuirkBuilder("DIY", "XIAO-WaterDual")
for ep, side in ((1, "Cold"), (2, "Hot")):
    builder.replaces(Dial, endpoint_id=ep)
    builder.removes_entity(EntityFilter(endpoint_id=ep, function=lambda e: isinstance(e, SmartEnergyMetering)))
    builder.adds_entity(
        InitialReading, endpoint_id=ep, cluster_id=Metering.cluster_id,
        unique_id_suffix="initial", unit="m³",
        force_create=True, translation_key=f"{side.lower()}_water_initial",
        fallback_name=f"{side} water initial",
    )
    builder.sensor(
        "current_summ_delivered", Metering.cluster_id, endpoint_id=ep,
        divisor=1000, unit="m³", device_class=SensorDeviceClass.WATER,
        state_class=SensorStateClass.TOTAL_INCREASING, suggested_display_precision=3,
        translation_key=f"{side.lower()}_water", reporting_config=report, fallback_name=f"{side} water",
    )
    builder.adds_entity(
        Calibration, endpoint_id=ep, cluster_id=Metering.cluster_id,
        min_value=0, max_value=4294967.295, step=0.001, mode="box", unit="m³",
        unique_id_suffix="calibrate", entity_type=EntityType.CONFIG, force_create=True,
        translation_key=f"calibrate_{side.lower()}", fallback_name=f"Calibrate {side.lower()} water",
    )
    for attr, label, unit in (("session_litres", "session", "L"), ("pulses", "water pulses", None)):
        builder.sensor(
            attr, Dial.cluster_id, endpoint_id=ep, unit=unit, suggested_display_precision=0,
            reporting_config=report, translation_key=f"{side.lower()}_{attr}", fallback_name=f"{side} {label}",
        )

builder.adds_entity(
    InstalledFirmware, cluster_id=Basic.cluster_id, endpoint_id=3,
    unique_id_suffix=Basic.AttributeDefs.sw_build_id.name,
    entity_type=EntityType.DIAGNOSTIC, force_create=True,
    translation_key="installed_firmware", fallback_name="Installed firmware",
)
builder.replaces(Settings, endpoint_id=3)
builder.number(
    "tx_power", Settings.cluster_id, endpoint_id=3, min_value=-8, max_value=8,
    step=4, unit="dBm", reporting_config=ReportingConfig(0, 21600, 1),
    translation_key="tx_power", fallback_name="Transmit power",
)
builder.removes_entity(EntityFilter(endpoint_id=3, cluster_id=1))
builder.sensor(
    "session_total", Settings.cluster_id, endpoint_id=3, unit="L",
    reporting_config=report, suggested_display_precision=0, translation_key="session_total", fallback_name="Total session",
)
for suffix, label, unit, kind, convert in (
    ("battery", "Battery", "%", SensorDeviceClass.BATTERY, charge),
    ("voltage", "Battery voltage", "V", SensorDeviceClass.VOLTAGE, lambda cv: cv / 100),
):
    builder.sensor(
        "centivolts", Settings.cluster_id, endpoint_id=3, unique_id_suffix=suffix,
        attribute_converter=convert, reporting_config=report, unit=unit,
        device_class=kind, state_class=SensorStateClass.MEASUREMENT,
        entity_type=EntityType.DIAGNOSTIC, fallback_name=label,
        suggested_display_precision=2 if unit == "V" else 0,
    )
for attr, label, low, high, unit in (
    ("litres_per_cycle", "Litres per cycle", 1, 65535, "L"),
    ("cold_closed", "Cold closed cycle", 0, 100, "%"),
    ("hot_closed", "Hot closed cycle", 0, 100, "%"),
    ("session_timeout", "Session timeout", 1, 600, "s"),
):
    builder.adds_entity(
        MeterSetting, cluster_id=Settings.cluster_id, endpoint_id=3, attribute_name=attr,
        min_value=low, max_value=high, step=1, unit=unit, mode="box", unique_id_suffix=attr,
        entity_type=EntityType.CONFIG, force_create=True, translation_key=attr, fallback_name=label,
    )
builder.add_to_registry()
