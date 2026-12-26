"""CIAS component URI grammar (schemas/CIAS.json $defs.component.properties.data.oneOf[1], the PEAS partUri).

The optional second key '&manufacturer=<exact manufacturerInfo.name>' (approved 2026-12-10) binds one record when
several manufacturers state one part number. Validated with the real sibling registry: the PSMA workspace layout
(<parent>/PEAS, MAS, CAS, ...) is required, and a missing sibling FAILS the test.

Run: pytest tests/test_component_uri.py
"""
import json
from pathlib import Path

import pytest
from jsonschema import Draft202012Validator
from referencing import Registry, Resource

REPO = Path(__file__).resolve().parents[1]
SIBLINGS = ["PEAS", "MAS", "CAS", "SAS", "RAS", "CTAS", "CONAS", "AAS", "TDAS", "EMAS", "TMAS", "FAS", "RFAS", "COAS"]


def _registry():
    resources = []
    for d in [REPO / "schemas"] + [REPO.parent / s / "schemas" for s in SIBLINGS]:
        for p in d.rglob("*.json") if d.is_dir() else []:
            doc = json.loads(p.read_text())
            if isinstance(doc, dict) and "$id" in doc:
                resources.append((doc["$id"], Resource.from_contents(doc)))
    assert (REPO.parent / "PEAS" / "schemas").is_dir(), "the PEAS sibling checkout is required"
    return Registry().with_resources(resources)


SCHEMA = json.loads((REPO / "schemas" / "CIAS.json").read_text())
REGISTRY = _registry()
COMPONENT = Draft202012Validator(
    {"$schema": "https://json-schema.org/draft/2020-12/schema", "$ref": "https://psma.com/cias/CIAS.json#/$defs/component"},
    registry=REGISTRY)
BRICK = Draft202012Validator(SCHEMA, registry=REGISTRY)


def test_schema_id():
    assert SCHEMA["$id"] == "https://psma.com/cias/CIAS.json"


@pytest.mark.parametrize("uri", [
    "TAS/data/mosfets.ndjson?partNumber=C3M0032120K",
    "TAS/data/circuits.ndjson?name=half-bridge",
    "TAS/data/mosfets.ndjson?placeholder=Q1",
    "TAS/data/magnetics.ndjson?partNumber=DFE201612E-1R0M%3DP2",
    "TAS/data/diodes.ndjson?partNumber=UF4007&manufacturer=Vishay",
    "TAS/data/diodes.ndjson?partNumber=UF4007&manufacturer=Taiwan Semiconductor",
    "TAS/data/bjts.ndjson?partNumber=CMPT3904 LEAD FREE&manufacturer=Central Semiconductor",
    "TAS/data/diodes.ndjson?partNumber=X1&manufacturer=A%26B Electronics",
])
def test_uri_accepted(uri):
    COMPONENT.validate({"name": "X", "data": uri})


@pytest.mark.parametrize("uri", [
    "TAS/data/diodes.ndjson?manufacturer=Vishay&partNumber=UF4007",            # keys reversed
    "TAS/data/diodes.ndjson?partNumber=UF4007&maker=Vishay",                   # unknown second key
    "TAS/data/circuits.ndjson?name=half-bridge&manufacturer=Vishay",           # manufacturer only after partNumber
    "TAS/data/mosfets.ndjson?placeholder=Q1&manufacturer=Vishay",
    "TAS/data/diodes.ndjson?partNumber=UF4007&manufacturer=Vishay&manufacturer=onsemi",   # repeated key
    "TAS/data/diodes.ndjson?partNumber=UF4007&manufacturer=",                  # empty value
    "TAS/data/diodes.ndjson?partNumber=UF4007&",                               # dangling '&'
    "TAS/data/diodes.ndjson?partNumber=UF4007&manufacturer=A=B",               # raw '=' in a value
    "TAS/data/diodes.ndjson?partNumber=A&B",                                   # raw '&' in a value
    "TAS/data/diodes.ndjson?partNumber=UF4007&manufacturer=Vishay?",           # raw '?' in a value
    "TAS/data/diodes.ndjson",                                                  # no query
    "TAS/data/diodes.json?partNumber=UF4007",                                  # not .ndjson
])
def test_uri_rejected(uri):
    assert list(COMPONENT.iter_errors({"name": "X", "data": uri})), uri


def test_example_validates():
    for p in sorted((REPO / "examples").glob("*.json")):
        BRICK.validate(json.loads(p.read_text()))


def test_schema_version_accepted_and_checked():
    brick = json.loads((REPO / "examples" / "rectifier_by_uri.json").read_text())
    BRICK.validate({**brick, "schemaVersion": "1.0.0"})
    assert list(BRICK.iter_errors({**brick, "schemaVersion": "one"}))


def test_brick_unknown_key_rejected():
    brick = json.loads((REPO / "examples" / "rectifier_by_uri.json").read_text())
    assert list(BRICK.iter_errors({**brick, "notAKey": 1}))
