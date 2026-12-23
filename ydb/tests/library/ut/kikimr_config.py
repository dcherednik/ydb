import pytest

from ydb.tests.library.harness.kikimr_config import KikimrConfigGenerator

from yql.essentials.providers.common.proto.gateways_config_pb2 import TGenericConnectorConfig


def test_kikimr_config_generator_generic_connector_config():
    generic_connector_config = TGenericConnectorConfig()
    generic_connector_config.Endpoint.host = "localhost"
    generic_connector_config.Endpoint.port = 50051
    generic_connector_config.UseSsl = False

    cfg_gen = KikimrConfigGenerator(generic_connector_config=generic_connector_config)
    yaml_config = cfg_gen.yaml_config

    assert yaml_config["query_service_config"]["generic"]["connector"]["endpoint"]["host"] == generic_connector_config.Endpoint.host
    assert yaml_config["query_service_config"]["generic"]["connector"]["endpoint"]["port"] == generic_connector_config.Endpoint.port
    assert yaml_config["query_service_config"]["generic"]["connector"]["use_ssl"] == generic_connector_config.UseSsl
    assert yaml_config["query_service_config"]["generic"]["default_settings"] == [
        {"name": "DateTimeFormat", "value": "string"},
        {"name": "UsePredicatePushdown", "value": "true"},
    ]
    assert yaml_config["feature_flags"]["enable_external_data_sources"] is True
    assert yaml_config["feature_flags"]["enable_script_execution_operations"] is True


def test_kikimr_config_generator_in_memory_pdisk_mode():
    cfg_gen = KikimrConfigGenerator(nodes=1, in_memory_pdisk_mode="HDD")

    pdisks = cfg_gen.yaml_config["blob_storage_config"]["service_set"]["pdisks"]
    assert len(pdisks) == 1
    assert pdisks[0]["path"].endswith(":HDD")


def test_kikimr_config_generator_rejects_unknown_in_memory_pdisk_mode():
    with pytest.raises(ValueError, match="Unsupported in-memory PDisk mode"):
        KikimrConfigGenerator(nodes=1, in_memory_pdisk_mode="TAPE")
