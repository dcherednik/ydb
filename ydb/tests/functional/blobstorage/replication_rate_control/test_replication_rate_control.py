#!/usr/bin/env python
# -*- coding: utf-8 -*-

import json
import logging
import os
import threading
import time
from contextlib import contextmanager
from urllib.request import urlopen

import grpc
import pytest
import yaml

from ydb.public.api.grpc.draft import ydb_distributed_storage_v1_pb2_grpc as distributed_storage_grpc
from ydb.public.api.protos.draft import ydb_dynamic_config_pb2 as dynamic_config
from ydb.public.api.protos.draft import ydb_distributed_storage_pb2 as distributed_storage
from ydb.public.api.protos.ydb_status_codes_pb2 import StatusIds
from ydb.tests.library.clients.kikimr_dynconfig_client import DynConfigClient
from ydb.tests.library.clients.kikimr_http_client import SwaggerClient
from ydb.tests.library.common.types import Erasure
from ydb.tests.library.harness.kikimr_config import KikimrConfigGenerator
from ydb.tests.library.harness.kikimr_runner import KiKiMR
from ydb.tests.library.kv.helpers import create_kv_tablets_and_wait_for_start


MIB = 1 << 20
DATA_SIZE = 512 * MIB
ADAPTIVE_DATA_SIZE = 1 << 30
VALUE_SIZE = 512 << 10
WRITE_LOAD_VALUE_SIZE = 480_000
VALUES_PER_REQUEST = 8

LOW_RATE = 2 * MIB
HIGH_RATE = 16 * MIB
LOW_RATE_WINDOW_SECONDS = 5
HIGH_RATE_WINDOW_SECONDS = 2
MIN_EXPECTED_RATE_FACTOR = 0.5
MAX_EXPECTED_RATE_FACTOR = 1.5

REPL_BYTES_COUNTER = "ReplVGetBytesReceived"
ADAPTIVE_INITIAL_RATE = 4 * MIB
ADAPTIVE_MIN_RATE = MIB // 16
ADAPTIVE_MAX_RATE = ADAPTIVE_INITIAL_RATE
FINISH_RATE = 32 * MIB
RATE_CHANGE_SAMPLE_SECONDS = 5

logger = logging.getLogger(__name__)


@pytest.fixture(scope="function")
def cluster():
    configurator = KikimrConfigGenerator(
        erasure=Erasure.BLOCK_4_2,
        nodes=9,
        tiny_mode=True,
        dynamic_storage_pools=[{
            "name": "dynamic_storage_pool:1",
            "kind": "hdd",
            "pdisk_user_kind": 0,
            "num_groups": 1,
        }],
        extra_grpc_services=["distributed_storage"],
        in_memory_pdisk_mode="HDD",
    )
    instance = KiKiMR(configurator=configurator)
    instance.start()
    try:
        yield instance
    finally:
        instance.stop()


@pytest.fixture(scope="function")
def dynconfig_client(cluster):
    node = cluster.nodes[1]
    client = DynConfigClient(node.host, node.grpc_port)
    try:
        yield client
    finally:
        client.close()


def stream_vdisks(stub):
    request = distributed_storage.StorageStateRequest(include_vdisks=True)
    vdisks = []
    for response in stub.StreamStorageState(request, timeout=30):
        assert response.status == StatusIds.SUCCESS, response
        if response.HasField("result"):
            for vdisk in response.result.vdisks:
                copy = distributed_storage.VDisk()
                copy.CopyFrom(vdisk)
                vdisks.append(copy)
    return vdisks


def vdisk_position(vdisk):
    return (
        vdisk.id.group_id,
        vdisk.id.fail_realm_idx,
        vdisk.id.fail_domain_idx,
        vdisk.id.vdisk_idx,
    )


def vslot_position(vdisk):
    return (
        vdisk.slot_id.node_id,
        vdisk.slot_id.pdisk_id,
        vdisk.slot_id.vslot_id,
    )


def wait_for_dynamic_vdisk(stub, predicate, description, timeout=240):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        candidates = [vdisk for vdisk in stream_vdisks(stub) if not vdisk.is_static]
        for vdisk in candidates:
            if predicate(vdisk):
                return vdisk
        time.sleep(1)
    raise TimeoutError("Dynamic VDisk did not become %s within %s seconds" % (description, timeout))


def get_initial_vdisks(stub, timeout=240):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        vdisks = [item for item in stream_vdisks(stub) if not item.is_static]
        if len(vdisks) == Erasure.BLOCK_4_2.min_fail_domains and all(item.ready for item in vdisks):
            assert len({item.id.group_id for item in vdisks}) == 1
            return vdisks
        time.sleep(1)
    raise TimeoutError("Dynamic group did not become ready within %s seconds" % timeout)


def find_target_pdisk(cluster, group_vdisks):
    occupied_nodes = {vdisk.slot_id.node_id for vdisk in group_vdisks}
    base_config = cluster.client.query_base_config().BaseConfig
    candidates = sorted(
        (pdisk.NodeId, pdisk.PDiskId)
        for pdisk in base_config.PDisk
        if pdisk.NodeId not in occupied_nodes
    )
    assert candidates, "No spare PDisk outside the dynamic group"
    return candidates[0]


def reassign_vdisk(stub, vdisk, target_pdisk):
    request = distributed_storage.ReassignVDiskRequest()
    request.vdisk_id.CopyFrom(vdisk.id)
    request.target_pdisk_id.node_id = target_pdisk[0]
    request.target_pdisk_id.pdisk_id = target_pdisk[1]

    response = stub.ReassignVDisk(request, timeout=180)
    assert response.operation.ready, response.operation
    assert response.operation.status == StatusIds.SUCCESS, response.operation

    result = distributed_storage.ReassignVDiskResult()
    assert response.operation.result.Unpack(result), response.operation.result
    assert (result.target_slot_id.node_id, result.target_slot_id.pdisk_id) == target_pdisk
    return result.target_slot_id


def make_dynamic_config(client):
    response = client.fetch_startup_config()
    assert response.operation.status == StatusIds.SUCCESS, response.operation

    result = dynamic_config.FetchStartupConfigResult()
    assert response.operation.result.Unpack(result), response.operation.result
    return {
        "metadata": {
            "kind": "MainConfig",
            "version": 0,
            "cluster": "",
        },
        "config": yaml.safe_load(result.config),
    }


def set_replication_rate(client, config, value):
    blob_storage_config = config["config"].setdefault("blob_storage_config", {})
    service_set = blob_storage_config.setdefault("service_set", {})
    repl_broker_config = service_set.setdefault("repl_broker_config", {})
    repl_broker_config["total_request_bytes_per_second"] = value

    response = client.replace_config(yaml.safe_dump(config))
    assert response.operation.status == StatusIds.SUCCESS, response.operation
    config["metadata"]["version"] += 1


def set_adaptive_replication_read_rate(client, config, min_rate, max_rate):
    blob_storage_config = config["config"].setdefault("blob_storage_config", {})
    service_set = blob_storage_config.setdefault("service_set", {})
    repl_broker_config = service_set.setdefault("repl_broker_config", {})
    repl_broker_config["media_type_quota"] = [{
        "type": "ROT",
        "read_bytes_per_second": min_rate,
        "adaptive_max_read_bytes_per_second": max_rate,
    }]

    response = client.replace_config(yaml.safe_dump(config))
    assert response.operation.status == StatusIds.SUCCESS, response.operation
    config["metadata"]["version"] += 1


def read_counter(node, sensor_name):
    url = "http://{}:{}/counters/counters=vdisks_extended/json".format(node.host, node.mon_port)
    with urlopen(url, timeout=30) as response:
        if response.status == 204:
            logger.warning(
                "no sensors on the vdisks_extended service of %s; "
                "is ExtendedVDiskCounters enabled and the node restarted since?",
                node.host)
            return 0
        counters = json.load(response)
    return sum(
        sensor.get("value", 0)
        for sensor in counters.get("sensors", [])
        if sensor.get("labels", {}).get("sensor") == sensor_name
    )


def read_repl_counters(node):
    url = "http://{}:{}/counters/json".format(node.host, node.mon_port)
    with urlopen(url, timeout=30) as response:
        counters = json.load(response)
    return {
        sensor["labels"]["sensor"]: sensor.get("value")
        for sensor in counters.get("sensors", [])
        if sensor.get("labels", {}).get("sensor", "").startswith("Repl")
    }


def read_pdisk_request_bytes(cluster, request_names, excluded_node_ids=()):
    total = 0
    for node_id, node in cluster.nodes.items():
        if node_id in excluded_node_ids:
            continue
        url = "http://{}:{}/counters/counters=pdisks/json".format(node.host, node.mon_port)
        with urlopen(url, timeout=30) as response:
            counters = json.load(response)
        total += sum(
            sensor.get("value", 0)
            for sensor in counters.get("sensors", [])
            if sensor.get("labels", {}).get("req") in request_names
            and sensor.get("labels", {}).get("sensor") == "Bytes"
        )
    return total


def read_online_rt_bytes(cluster, excluded_node_ids=()):
    return read_pdisk_request_bytes(cluster, {"ReadOnlineRt"}, excluded_node_ids)


def read_foreground_write_bytes(cluster, excluded_node_ids=()):
    return read_pdisk_request_bytes(cluster, {"WriteLog", "WriteHugeUser"}, excluded_node_ids)


def wait_for_counter_increase(node, sensor_name, initial_value, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = read_counter(node, sensor_name)
        if value > initial_value:
            return value
        time.sleep(0.5)
    raise TimeoutError(
        "Counter %s did not increase within %s seconds; replication counters: %s"
        % (sensor_name, timeout, read_repl_counters(node))
    )


def measure_rate(node, sensor_name, duration):
    initial_value = read_counter(node, sensor_name)
    started_at = time.monotonic()
    time.sleep(duration)
    final_value = read_counter(node, sensor_name)
    elapsed = time.monotonic() - started_at
    logger.info("%s increased from %d to %d bytes over %.2f seconds",
                sensor_name, initial_value, final_value, elapsed)
    assert final_value > initial_value, "%s did not increase during measurement" % sensor_name
    return (final_value - initial_value) / elapsed


def assert_rate_matches_limit(measured_rate, configured_rate, phase):
    min_expected_rate = configured_rate * MIN_EXPECTED_RATE_FACTOR
    max_expected_rate = configured_rate * MAX_EXPECTED_RATE_FACTOR
    assert min_expected_rate <= measured_rate <= max_expected_rate, (
        "%s replication rate %.2f MiB/s is outside the expected range "
        "[%.2f, %.2f] MiB/s for the configured %.2f MiB/s limit"
        % (
            phase,
            measured_rate / MIB,
            min_expected_rate / MIB,
            max_expected_rate / MIB,
            configured_rate / MIB,
        )
    )


def wait_for_rate_above(node, sensor_name, threshold, timeout=30):
    deadline = time.monotonic() + timeout
    previous_time = time.monotonic()
    previous_value = read_counter(node, sensor_name)
    while time.monotonic() < deadline:
        time.sleep(1)
        current_time = time.monotonic()
        current_value = read_counter(node, sensor_name)
        rate = (current_value - previous_value) / (current_time - previous_time)
        if rate >= threshold:
            return rate
        previous_time = current_time
        previous_value = current_value
    raise TimeoutError(
        "Counter %s did not reach %.2f MiB/s within %s seconds"
        % (sensor_name, threshold / MIB, timeout)
    )


def wait_for_rate_below(node, sensor_name, threshold, timeout=45):
    deadline = time.monotonic() + timeout
    consecutive_samples = 0
    last_rate = None
    while time.monotonic() < deadline:
        initial_time = time.monotonic()
        initial_value = read_counter(node, sensor_name)
        time.sleep(RATE_CHANGE_SAMPLE_SECONDS)
        elapsed = time.monotonic() - initial_time
        final_value = read_counter(node, sensor_name)
        last_rate = (final_value - initial_value) / elapsed
        if 0 < last_rate <= threshold:
            consecutive_samples += 1
            if consecutive_samples == 2:
                return last_rate
        else:
            consecutive_samples = 0
    raise TimeoutError(
        "Counter %s did not stay below %.2f MiB/s within %s seconds; last rate %.2f MiB/s"
        % (sensor_name, threshold / MIB, timeout, (last_rate or 0) / MIB)
    )


def wait_for_online_rt_load(cluster, initial_value, excluded_node_ids=(), timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = read_online_rt_bytes(cluster, excluded_node_ids)
        if value > initial_value:
            return value
        time.sleep(1)
    raise TimeoutError("ReadOnlineRt.Bytes did not increase under foreground load")


def wait_for_foreground_write_load(cluster, initial_value, excluded_node_ids=(), timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = read_foreground_write_bytes(cluster, excluded_node_ids)
        if value > initial_value:
            return value
        time.sleep(1)
    raise TimeoutError("WriteLog.Bytes and WriteHugeUser.Bytes did not increase under foreground load")


@contextmanager
def fast_read_load(cluster, table_path, keys, workers=4):
    stop = threading.Event()
    errors = []

    def run(worker_index):
        index = worker_index
        try:
            while not stop.is_set():
                response = cluster.kv_client.kv_read(
                    table_path,
                    partition_id=0,
                    key=keys[index % len(keys)],
                )
                if response.operation.status != StatusIds.SUCCESS:
                    raise AssertionError("foreground read failed: %s" % response)
                index += workers
        except Exception as error:  # propagate worker failures to the test thread
            errors.append(error)
            stop.set()

    threads = [
        threading.Thread(target=run, args=(index,), name="fast-read-load-%d" % index)
        for index in range(workers)
    ]
    for thread in threads:
        thread.start()
    try:
        yield
    finally:
        stop.set()
        for thread in threads:
            thread.join(timeout=30)
        assert not [thread.name for thread in threads if thread.is_alive()], "FastRead workers did not stop"
        if errors:
            raise errors[0]


@contextmanager
def foreground_write_load(cluster, table_path, keys, value, workers=4):
    stop = threading.Event()
    errors = []

    def run(worker_index):
        index = worker_index
        try:
            while not stop.is_set():
                response = cluster.kv_client.kv_write(
                    table_path,
                    partition_id=0,
                    key=keys[index % len(keys)],
                    value=value,
                    channel=2,
                )
                if response.operation.status != StatusIds.SUCCESS:
                    raise AssertionError("foreground write failed: %s" % response)
                index += workers
        except Exception as error:  # propagate worker failures to the test thread
            errors.append(error)
            stop.set()

    threads = [
        threading.Thread(target=run, args=(index,), name="foreground-write-load-%d" % index)
        for index in range(workers)
    ]
    for thread in threads:
        thread.start()
    try:
        yield
    finally:
        stop.set()
        for thread in threads:
            thread.join(timeout=30)
        assert not [thread.name for thread in threads if thread.is_alive()], "Foreground write workers did not stop"
        if errors:
            raise errors[0]


def write_test_data(cluster, table_path, data_size=DATA_SIZE):
    node = cluster.nodes[1]
    swagger = SwaggerClient(node.host, node.mon_port)
    create_kv_tablets_and_wait_for_start(
        cluster.client,
        cluster.kv_client,
        swagger,
        number_of_tablets=1,
        path=table_path,
        timeout_seconds=120,
    )

    value = os.urandom(VALUE_SIZE)
    keys = ["key-%06d" % index for index in range(data_size // VALUE_SIZE)]
    for offset in range(0, len(keys), VALUES_PER_REQUEST):
        response = cluster.kv_client.kv_writes(
            table_path,
            partition_id=0,
            kv_pairs=[(key, value) for key in keys[offset:offset + VALUES_PER_REQUEST]],
            # Public channel 2 is MAIN: keep the values as separate blobs.
            # Channel 1 is INLINE, whose tablet data can be compacted and
            # collected, leaving too little replication work for both samples.
            channel=2,
        )
        assert response.operation.status == StatusIds.SUCCESS, response
    return value, keys


def test_replication_rate_control_is_applied_at_runtime(cluster, dynconfig_client):
    config = make_dynamic_config(dynconfig_client)
    set_replication_rate(dynconfig_client, config, LOW_RATE)

    table_path = "/Root/replication-rate-control"
    value, keys = write_test_data(cluster, table_path)

    node = cluster.nodes[1]
    endpoint = "{}:{}".format(node.host, node.grpc_port)
    with grpc.insecure_channel(endpoint) as channel:
        stub = distributed_storage_grpc.DistributedStorageServiceStub(channel)
        group_vdisks = get_initial_vdisks(stub)
        source_vdisk = max(group_vdisks, key=lambda item: item.allocated_size)
        target_pdisk = find_target_pdisk(cluster, group_vdisks)
        target_node = cluster.nodes[target_pdisk[0]]

        initial_counter = read_counter(target_node, REPL_BYTES_COUNTER)
        target_slot = reassign_vdisk(stub, source_vdisk, target_pdisk)

        position = vdisk_position(source_vdisk)
        target_slot_position = (
            target_slot.node_id,
            target_slot.pdisk_id,
            target_slot.vslot_id,
        )
        wait_for_dynamic_vdisk(
            stub,
            lambda item: (
                vdisk_position(item) == position
                and item.id.group_generation > source_vdisk.id.group_generation
                and vslot_position(item) == target_slot_position
                and not item.ready
            ),
            "reassigned and replicating",
        )
        wait_for_counter_increase(target_node, REPL_BYTES_COUNTER, initial_counter)
        wait_for_rate_above(
            target_node,
            REPL_BYTES_COUNTER,
            LOW_RATE * MIN_EXPECTED_RATE_FACTOR,
        )

        low_rate = measure_rate(target_node, REPL_BYTES_COUNTER, LOW_RATE_WINDOW_SECONDS)
        assert_rate_matches_limit(low_rate, LOW_RATE, "Low")

        set_replication_rate(dynconfig_client, config, HIGH_RATE)
        wait_for_rate_above(
            target_node,
            REPL_BYTES_COUNTER,
            HIGH_RATE * MIN_EXPECTED_RATE_FACTOR,
        )
        high_rate = measure_rate(target_node, REPL_BYTES_COUNTER, HIGH_RATE_WINDOW_SECONDS)
        logger.info(
            "Measured replication rates: low %.2f MiB/s, high %.2f MiB/s",
            low_rate / MIB,
            high_rate / MIB,
        )
        assert_rate_matches_limit(high_rate, HIGH_RATE, "High")

        wait_for_dynamic_vdisk(
            stub,
            lambda item: (
                vdisk_position(item) == position
                and item.id.group_generation > source_vdisk.id.group_generation
                and vslot_position(item) == target_slot_position
                and item.ready
            ),
            "fully replicated and ready",
        )

    for key in (keys[0], keys[-1]):
        response = cluster.kv_client.kv_read(table_path, partition_id=0, key=key)
        assert response.operation.status == StatusIds.SUCCESS, response
        assert value in response.operation.result.value


@pytest.mark.parametrize("load_kind", ["read", "write"])
def test_adaptive_replication_read_rate_follows_foreground_load(cluster, dynconfig_client, load_kind):
    config = make_dynamic_config(dynconfig_client)
    # Start from a known high rate. Lowering only the minimum while adaptive
    # control remains enabled preserves CurrentRate until foreground load is
    # observed, which makes the following decrease unambiguous.
    set_adaptive_replication_read_rate(
        dynconfig_client,
        config,
        ADAPTIVE_INITIAL_RATE,
        ADAPTIVE_INITIAL_RATE,
    )

    table_path = "/Root/adaptive-replication-rate-control"
    value, keys = write_test_data(cluster, table_path, ADAPTIVE_DATA_SIZE)
    write_load_value = os.urandom(WRITE_LOAD_VALUE_SIZE)
    write_load_keys = ["write-load-%03d" % index for index in range(64)]

    control_node = cluster.nodes[1]
    endpoint = "{}:{}".format(control_node.host, control_node.grpc_port)
    with grpc.insecure_channel(endpoint) as channel:
        stub = distributed_storage_grpc.DistributedStorageServiceStub(channel)
        group_vdisks = get_initial_vdisks(stub)
        source_vdisk = max(
            (item for item in group_vdisks if item.slot_id.node_id != control_node.node_id),
            key=lambda item: item.allocated_size,
        )
        target_pdisk = find_target_pdisk(cluster, group_vdisks)
        target_node = cluster.nodes[target_pdisk[0]]

        initial_repl_bytes = read_counter(target_node, REPL_BYTES_COUNTER)
        target_slot = reassign_vdisk(stub, source_vdisk, target_pdisk)
        position = vdisk_position(source_vdisk)
        target_slot_position = (
            target_slot.node_id,
            target_slot.pdisk_id,
            target_slot.vslot_id,
        )

        def is_target_vdisk(item, ready):
            return (
                vdisk_position(item) == position
                and item.id.group_generation > source_vdisk.id.group_generation
                and vslot_position(item) == target_slot_position
                and item.ready == ready
            )

        wait_for_dynamic_vdisk(
            stub,
            lambda item: is_target_vdisk(item, False),
            "reassigned and replicating",
        )
        # Reassignment leaves the old VDisk as a donor. Reads from that donor
        # do not share a PDisk with foreground traffic after the membership
        # change, so they cannot exercise adaptive control. Stop it and make
        # the target reconstruct data from the remaining group VDisks.
        stopped_donor_node_id = source_vdisk.slot_id.node_id
        cluster.nodes[stopped_donor_node_id].stop()
        wait_for_counter_increase(target_node, REPL_BYTES_COUNTER, initial_repl_bytes)
        high_rate = measure_rate(target_node, REPL_BYTES_COUNTER, 5)
        # This is the aggregate received by the target from several source
        # PDisks, while ADAPTIVE_INITIAL_RATE is a limit for each source.
        assert high_rate >= ADAPTIVE_INITIAL_RATE, (
            "initial aggregate replication rate %.2f MiB/s is unexpectedly low"
            % (high_rate / MIB)
        )

        set_adaptive_replication_read_rate(
            dynconfig_client,
            config,
            ADAPTIVE_MIN_RATE,
            ADAPTIVE_MAX_RATE,
        )

        excluded_node_ids = {stopped_donor_node_id}
        if load_kind == "read":
            initial_load_bytes = read_online_rt_bytes(cluster, excluded_node_ids)
            load = fast_read_load(cluster, table_path, keys)
        else:
            initial_load_bytes = read_foreground_write_bytes(cluster, excluded_node_ids)
            load = foreground_write_load(cluster, table_path, write_load_keys, write_load_value)

        with load:
            if load_kind == "read":
                wait_for_online_rt_load(cluster, initial_load_bytes, excluded_node_ids)
            else:
                wait_for_foreground_write_load(cluster, initial_load_bytes, excluded_node_ids)
            low_rate = wait_for_rate_below(
                target_node,
                REPL_BYTES_COUNTER,
                high_rate * 0.25,
            )

        # Removing foreground contention is not enough to recover immediately:
        # the controller requires six good five-second windows.
        held_rate = measure_rate(target_node, REPL_BYTES_COUNTER, 10)
        assert held_rate < high_rate * 0.8, (
            "replication rate recovered before the increase window elapsed: "
            "high %.2f MiB/s, loaded %.2f MiB/s, held %.2f MiB/s"
            % (high_rate / MIB, low_rate / MIB, held_rate / MIB)
        )
        recovered_rate = wait_for_rate_above(
            target_node,
            REPL_BYTES_COUNTER,
            held_rate * 1.3,
            timeout=50,
        )
        logger.info(
            "Adaptive replication rates under %s load: high %.2f MiB/s, loaded %.2f MiB/s, "
            "held %.2f MiB/s, recovered %.2f MiB/s",
            load_kind,
            high_rate / MIB,
            low_rate / MIB,
            held_rate / MIB,
            recovered_rate / MIB,
        )

        # Speed up the tail while still exercising the same adaptive config
        # path, then verify that replication completes and the data is valid.
        set_adaptive_replication_read_rate(
            dynconfig_client,
            config,
            FINISH_RATE,
            FINISH_RATE,
        )
        wait_for_dynamic_vdisk(
            stub,
            lambda item: is_target_vdisk(item, True),
            "fully replicated and ready",
        )

    for key in (keys[0], keys[-1]):
        response = cluster.kv_client.kv_read(table_path, partition_id=0, key=key)
        assert response.operation.status == StatusIds.SUCCESS, response
        assert value in response.operation.result.value

    if load_kind == "write":
        response = cluster.kv_client.kv_read(table_path, partition_id=0, key=write_load_keys[0])
        assert response.operation.status == StatusIds.SUCCESS, response
        assert write_load_value in response.operation.result.value
