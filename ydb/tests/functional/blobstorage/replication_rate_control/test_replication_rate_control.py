#!/usr/bin/env python
# -*- coding: utf-8 -*-

import json
import logging
import os
import threading
import time
from contextlib import contextmanager
from urllib.parse import urlencode
from urllib.request import Request, urlopen

import pytest

from ydb.core.protos import msgbus_pb2
from ydb.public.api.protos.ydb_status_codes_pb2 import StatusIds
from ydb.tests.library.clients.kikimr_http_client import SwaggerClient
from ydb.tests.library.common.types import Erasure
from ydb.tests.library.harness.kikimr_config import KikimrConfigGenerator
from ydb.tests.library.harness.kikimr_runner import KiKiMR
from ydb.tests.library.kv.helpers import create_kv_tablets_and_wait_for_start


MIB = 1 << 20
DATA_SIZE = 512 * MIB
ADAPTIVE_DATA_SIZE = 4 << 30
VALUE_SIZE = 4 * MIB
WRITE_LOAD_VALUE_SIZE = 4 * MIB

LOW_RATE = 2 * MIB
HIGH_RATE = 16 * MIB
LOW_RATE_WINDOW_SECONDS = 5
HIGH_RATE_WINDOW_SECONDS = 2

REPL_RATE_CONTROL = "VDiskControls.ReplTotalRequestBytesPerSecond"
REPL_PDISK_READ_RATE_CONTROL = "VDiskControls.ReplPDiskReadBytesPerSecondHDD"
REPL_BYTES_COUNTER = "ReplVGetBytesReceived"
ADAPTIVE_INITIAL_RATE = 4 * MIB
ADAPTIVE_MIN_RATE = MIB // 16
ADAPTIVE_MAX_RATE = ADAPTIVE_INITIAL_RATE
FINISH_RATE = 32 * MIB
RATE_CHANGE_SAMPLE_SECONDS = 5

logger = logging.getLogger(__name__)


def make_cluster_configurator(adaptive):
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
        in_memory_pdisk_mode="HDD",
    )
    if adaptive:
        configurator.yaml_config["blob_storage_config"]["service_set"]["repl_broker_config"] = {
            "media_type_quota": [{
                "type": "ROT",
                "read_bytes_per_second": ADAPTIVE_INITIAL_RATE,
                "adaptive_max_read_bytes_per_second": ADAPTIVE_MAX_RATE,
            }],
        }
    return configurator


@pytest.fixture(scope="function")
def cluster():
    configurator = make_cluster_configurator(adaptive=False)
    instance = KiKiMR(configurator=configurator)
    instance.start()
    try:
        yield instance
    finally:
        instance.stop()


@pytest.fixture(scope="function")
def adaptive_cluster():
    configurator = make_cluster_configurator(adaptive=True)
    instance = KiKiMR(configurator=configurator)
    instance.start()
    try:
        yield instance
    finally:
        instance.stop()


def query_base_config(cluster):
    request = msgbus_pb2.TBlobStorageConfigRequest(Domain=1)
    request.Request.Rollback = True
    request.Request.Command.add().QueryBaseConfig.SetInParent()

    response = cluster.client.send(request, "BlobStorageConfig")
    assert response.Status == 1, response
    config_response = response.BlobStorageConfigResponse
    assert len(config_response.Status) == 1, config_response
    assert config_response.Status[0].Success, config_response.Status[0]
    return config_response.Status[0].BaseConfig


def wait_for_vdisk(cluster, predicate, description, timeout=240):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        for vdisk in query_base_config(cluster).VSlot:
            if predicate(vdisk):
                return vdisk
        time.sleep(1)
    raise TimeoutError("Dynamic VDisk did not become %s within %s seconds" % (description, timeout))


def get_initial_vdisks(cluster, timeout=240):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        base_config = query_base_config(cluster)
        groups = [
            group for group in base_config.Group
            if (
                group.BoxId == 1
                and group.StoragePoolId == 1
                and group.OperatingStatus == 1
                and not group.HasField("VirtualGroupInfo")
            )
        ]
        populated_groups = []
        for group in groups:
            vdisks = [item for item in base_config.VSlot if item.GroupId == group.GroupId]
            allocated_size = sum(item.AllocatedSize for item in vdisks)
            if len(vdisks) == Erasure.BLOCK_4_2.min_fail_domains and allocated_size:
                populated_groups.append((allocated_size, vdisks))
        if populated_groups:
            return max(populated_groups, key=lambda item: item[0])[1]
        time.sleep(1)
    raise TimeoutError("Dynamic group did not become ready within %s seconds" % timeout)


def find_target_pdisk(cluster, group_vdisks):
    occupied_nodes = {vdisk.VSlotId.NodeId for vdisk in group_vdisks}
    base_config = query_base_config(cluster)
    candidates = sorted(
        (pdisk.NodeId, pdisk.PDiskId)
        for pdisk in base_config.PDisk
        if pdisk.NodeId not in occupied_nodes
    )
    assert candidates, "No spare PDisk outside the dynamic group"
    return candidates[0]


def reassign_vdisk(cluster, vdisk, target_pdisk):
    request = msgbus_pb2.TBlobStorageConfigRequest(Domain=1)
    command = request.Request.Command.add().ReassignGroupDisk
    command.GroupId = vdisk.GroupId
    command.GroupGeneration = vdisk.GroupGeneration
    command.FailRealmIdx = vdisk.FailRealmIdx
    command.FailDomainIdx = vdisk.FailDomainIdx
    command.VDiskIdx = vdisk.VDiskIdx
    command.TargetPDiskId.NodeId = target_pdisk[0]
    command.TargetPDiskId.PDiskId = target_pdisk[1]

    response = cluster.client.send(request, "BlobStorageConfig")
    assert response.Status == 1, response
    config_response = response.BlobStorageConfigResponse
    logger.info(
        "Reassigning group %s generation %s position %s:%s:%s from VSlot %s to PDisk %s; response: %s",
        vdisk.GroupId,
        vdisk.GroupGeneration,
        vdisk.FailRealmIdx,
        vdisk.FailDomainIdx,
        vdisk.VDiskIdx,
        vdisk.VSlotId,
        target_pdisk,
        config_response,
    )
    assert len(config_response.Status) == 1, config_response
    assert config_response.Status[0].Success, config_response.Status[0]
    assert config_response.Success, config_response


def set_icb(node, name, value):
    url = "http://{}:{}/actors/icb".format(node.host, node.mon_port)
    data = urlencode({name: value}).encode("ascii")
    with urlopen(Request(url, data=data, method="POST"), timeout=30) as response:
        assert response.status == 200
        body = response.read().decode("utf-8")
    expected_input = "name='{}' type='text' value='{}'".format(name, value)
    assert expected_input in body, "ICB did not apply {}={}".format(name, value)


def set_icb_on_running_nodes(cluster, name, value):
    for node in cluster.nodes.values():
        if node.is_alive():
            set_icb(node, name, value)


def read_counter(node, sensor_name):
    url = "http://{}:{}/counters/json".format(node.host, node.mon_port)
    with urlopen(url, timeout=30) as response:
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
    started_at = time.monotonic()
    initial_value = read_counter(node, sensor_name)
    time.sleep(duration)
    final_value = read_counter(node, sensor_name)
    elapsed = time.monotonic() - started_at
    assert final_value > initial_value, "%s did not increase during measurement" % sensor_name
    return (final_value - initial_value) / elapsed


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
    for key in keys:
        response = cluster.kv_client.kv_write(
            table_path,
            partition_id=0,
            key=key,
            value=value,
        )
        assert response.operation.status == StatusIds.SUCCESS, response
    return value, keys


def test_replication_rate_control_is_applied_at_runtime(cluster):
    table_path = "/Root/replication-rate-control"
    value, keys = write_test_data(cluster, table_path)

    group_vdisks = get_initial_vdisks(cluster)
    source_vdisk = max(group_vdisks, key=lambda item: item.AllocatedSize)
    target_pdisk = find_target_pdisk(cluster, group_vdisks)
    target_node = cluster.nodes[target_pdisk[0]]

    set_icb(target_node, REPL_RATE_CONTROL, LOW_RATE)
    initial_counter = read_counter(target_node, REPL_BYTES_COUNTER)
    reassign_vdisk(cluster, source_vdisk, target_pdisk)

    wait_for_counter_increase(target_node, REPL_BYTES_COUNTER, initial_counter)

    low_rate = measure_rate(target_node, REPL_BYTES_COUNTER, LOW_RATE_WINDOW_SECONDS)
    assert low_rate <= LOW_RATE * 1.5, (
        "Low replication rate %.2f MiB/s exceeds the configured %.2f MiB/s"
        % (low_rate / MIB, LOW_RATE / MIB)
    )

    set_icb(target_node, REPL_RATE_CONTROL, HIGH_RATE)
    wait_for_rate_above(target_node, REPL_BYTES_COUNTER, low_rate * 2.5)
    high_rate = measure_rate(target_node, REPL_BYTES_COUNTER, HIGH_RATE_WINDOW_SECONDS)
    logger.info(
        "Measured replication rates: low %.2f MiB/s, high %.2f MiB/s",
        low_rate / MIB,
        high_rate / MIB,
    )
    assert high_rate >= low_rate * 2.5, (
        "Replication rate did not increase enough after the runtime ICB update: "
        "low %.2f MiB/s, high %.2f MiB/s"
        % (low_rate / MIB, high_rate / MIB)
    )

    wait_for_vdisk(
        cluster,
        lambda item: (
            item.GroupId == source_vdisk.GroupId
            and (item.VSlotId.NodeId, item.VSlotId.PDiskId) == target_pdisk
            and item.Ready
        ),
        "fully replicated and ready",
    )

    for key in (keys[0], keys[-1]):
        response = cluster.kv_client.kv_read(table_path, partition_id=0, key=key)
        assert response.operation.status == StatusIds.SUCCESS, response
        assert value in response.operation.result.value


@pytest.mark.parametrize("load_kind", ["read", "write"])
def test_adaptive_replication_read_rate_follows_foreground_load(adaptive_cluster, load_kind):
    cluster = adaptive_cluster
    table_path = "/Root/adaptive-replication-rate-control"
    value, keys = write_test_data(cluster, table_path, ADAPTIVE_DATA_SIZE)
    write_load_value = os.urandom(WRITE_LOAD_VALUE_SIZE)
    write_load_keys = ["write-load-%03d" % index for index in range(64)]

    control_node = cluster.nodes[1]
    group_vdisks = get_initial_vdisks(cluster)
    source_vdisk = max(
        (item for item in group_vdisks if item.VSlotId.NodeId != control_node.node_id),
        key=lambda item: item.AllocatedSize,
    )
    target_pdisk = find_target_pdisk(cluster, group_vdisks)
    target_node = cluster.nodes[target_pdisk[0]]

    initial_repl_bytes = read_counter(target_node, REPL_BYTES_COUNTER)
    reassign_vdisk(cluster, source_vdisk, target_pdisk)

    def is_target_vdisk(item, ready):
        return (
            item.GroupId == source_vdisk.GroupId
            and (item.VSlotId.NodeId, item.VSlotId.PDiskId) == target_pdisk
            and item.Ready == ready
        )

    wait_for_vdisk(cluster, lambda item: is_target_vdisk(item, False), "reassigned and replicating")
    # Reassignment leaves the old VDisk as a donor. Stop it so that recovery
    # reads come from the remaining group PDisks where foreground load runs.
    stopped_donor_node_id = source_vdisk.VSlotId.NodeId
    cluster.nodes[stopped_donor_node_id].stop()
    wait_for_counter_increase(target_node, REPL_BYTES_COUNTER, initial_repl_bytes)
    high_rate = measure_rate(target_node, REPL_BYTES_COUNTER, 5)
    assert high_rate >= ADAPTIVE_INITIAL_RATE, (
        "initial aggregate replication rate %.2f MiB/s is unexpectedly low"
        % (high_rate / MIB)
    )

    # The adaptive maximum comes from startup config in stream-nb-25-3. ICB
    # remains the runtime source of the minimum/static rate.
    set_icb_on_running_nodes(cluster, REPL_PDISK_READ_RATE_CONTROL, ADAPTIVE_MIN_RATE)

    excluded_node_ids = {stopped_donor_node_id}
    if load_kind == "read":
        initial_load_bytes = read_online_rt_bytes(cluster, excluded_node_ids)
        load = fast_read_load(cluster, table_path, keys)
    else:
        initial_load_bytes = read_foreground_write_bytes(cluster, excluded_node_ids)
        load = foreground_write_load(cluster, table_path, write_load_keys, write_load_value, workers=16)

    with load:
        if load_kind == "read":
            wait_for_online_rt_load(cluster, initial_load_bytes, excluded_node_ids)
        else:
            wait_for_foreground_write_load(cluster, initial_load_bytes, excluded_node_ids)
        low_rate = wait_for_rate_below(target_node, REPL_BYTES_COUNTER, high_rate * 0.25)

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

    # A minimum above AdaptiveMaxReadBytesPerSecond makes the adaptive range
    # invalid, so the branch-specific ICB fallback applies this static rate.
    set_icb_on_running_nodes(cluster, REPL_PDISK_READ_RATE_CONTROL, FINISH_RATE)
    wait_for_vdisk(cluster, lambda item: is_target_vdisk(item, True), "fully replicated and ready")

    for key in (keys[0], keys[-1]):
        response = cluster.kv_client.kv_read(table_path, partition_id=0, key=key)
        assert response.operation.status == StatusIds.SUCCESS, response
        assert value in response.operation.result.value

    if load_kind == "write":
        response = cluster.kv_client.kv_read(table_path, partition_id=0, key=write_load_keys[0])
        assert response.operation.status == StatusIds.SUCCESS, response
        assert write_load_value in response.operation.result.value
