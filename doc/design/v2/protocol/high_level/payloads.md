# UDF Protocol v2: High-Level Payload Contracts

This document defines the named payloads used by the current high-level protocol. Every payload is carried in
`Payloads(...)`. A scalar value uses `StringPayload` directly. A payload marked JSON uses a `StringPayload` whose
value is UTF-8 JSON conforming to its linked schema.

## Protocol Identification

The repository-defined high-level protocol identifies itself during connection initialization by sending the following
payloads together with `ServerCapabilities` in one control-stream `ControlMessage` on `stream_id = 0`:

| Name | Value | Meaning |
| --- | --- | --- |
| `high_level_name` | `exasol.udf` | Identifies this high-level protocol. |
| `high_level_version` | `2.0-dev` | Identifies the high-level protocol version. |

Both values use `StringPayload`. Generic low-level implementations may ignore unrecognized capability payload names.

## Metadata Lifecycle

Unless stated otherwise, script, call, and column metadata follow the same lifecycle rules:

- metadata may be sent on control stream `0` before any call, between calls, or in the same `StreamMessage` as
  `OpenCall`;
- metadata sent before any call or between calls applies to subsequent calls;
- metadata sent with `OpenCall` applies to that call and subsequent calls;
- the latest received instance replaces the previous instance of the same metadata type or named value; and
- metadata is not sent during an active call.

Run schemas use the metadata lifecycle with these direction-specific rules. The DB may send an `input_data_schema`
payload on control stream `0` before calls or between calls so the runner can initialize early; this payload is never
included in `OpenCall`. The DB sends the authoritative input schema for each Run as the native low-level
`ControlMessage.data_schema` attribute on that call's stream. This schema is authoritative for the Run and replaces
the cached input schema. The DB may send `output_data_schema` on control stream `0` before calls or between calls, or
with `OpenCall`. For both named schema payloads, the latest value applies to subsequent Runs until replaced.

## Script Metadata

After the `Server` sends `ServerCapabilities`, `DB` may set the connection's script metadata on control stream `0`
before any call is sent, between calls, or in a call-opening message. It sends these `StringPayload` values together or
in separate messages:

| Name | Value | Meaning |
| --- | --- | --- |
| `script_name` | string | Name of the script used by subsequent `Run` or Function calls. |
| `script_source` | string | Source code of that script. |

Script metadata must be received before a `Run` or Function call that uses it, either before the call or in the same
call-opening message. The shared [metadata lifecycle](#metadata-lifecycle) rules define when it is valid and how later
values replace earlier values.

## Call Metadata

Every `Run` and Function call uses one `call_metadata` JSON payload. It may be sent on control stream `0` before any
call is sent or between calls, or in the same `StreamMessage` as `OpenCall`. It conforms to
[call_metadata.schema.json](../../../../../udf-runner-cpp/v2/json_schema/call_metadata.schema.json) and supplies the
per-invocation execution context and iterator settings. It follows the shared [metadata lifecycle](#metadata-lifecycle)
rules.

`Run` does not use a `column_metadata` JSON payload. Its input and output `DataSchema` fields carry Exasol logical
column metadata in `Field.custom_metadata`; the Arrow `Field.type` independently specifies the physical wire type.
The named `input_data_schema` and `output_data_schema` payloads use `BinaryPayload`; each `value` is a standalone
FlatBuffer rooted at `DataSchema`, using the existing low-level definition, not a serialized `Frame`. The DB sends
`input_data_schema` only before `OpenCall`; `OpenCall` instead carries the authoritative native low-level input
`ControlMessage.data_schema` on the Run stream. The DB may send `output_data_schema` before `OpenCall` or with it. The
runner validates the effective output schema and announces it as the native `DataSchema` on its output direction
before sending its first batch.

Function calls keep the existing `column_metadata` JSON payload, its
[column_metadata.schema.json](../../../../../udf-runner-cpp/v2/json_schema/column_metadata.schema.json) contract, and
the shared [metadata lifecycle](#metadata-lifecycle). Column `type` values use official Exasol type families, while
`type_name` carries the complete parameterized Exasol SQL declaration. The shared column-definition contract remains
defined in [column.schema.json](../../../../../udf-runner-cpp/v2/json_schema/column.schema.json).

See the [call metadata example](examples/call_metadata.json).

The existing `size`, `precision`, and `scale` properties remain part of the Exasol logical column metadata. The
following definitions show how the additional mapped types expose their parameters without requiring the consumer to
parse `type_name`:

See the [column definitions example](examples/column_definitions.json).

Unsigned 64-bit values in JSON payload bodies are decimal strings so JSON implementations do not lose precision.

## Function Calls

`Function` is a family of DB-opened, non-streaming calls. Each operation uses its operation name as
`OpenCall.call_name`, uses the applicable `call_metadata` and `column_metadata`, and has the following operation-specific payload contract.

| Call name | Request payload | Result payload |
| --- | --- | --- |
| `default_output_columns` | None | `default_output_columns_result`: `StringPayload` |
| `virtual_schema_adapter` | `virtual_schema_request`: `StringPayload` | `virtual_schema_result`: `StringPayload` |
| `generate_sql_for_import_spec` | `import_specification`: JSON | `import_specification_result`: `StringPayload` |
| `generate_sql_for_export_spec` | `export_specification`: JSON | `export_specification_result`: `StringPayload` |

The virtual-schema request and all Function results retain their existing string representation. Their contents are
defined by the respective script API, not by this transport protocol.

`import_specification` conforms to
[import_specification.schema.json](../../../../../udf-runner-cpp/v2/json_schema/import_specification.schema.json).
See the [import specification example](examples/import_specification.json).

`export_specification` conforms to
[export_specification.schema.json](../../../../../udf-runner-cpp/v2/json_schema/export_specification.schema.json).
See the [export specification example](examples/export_specification.json).

## Cleanup Call

`cleanup` is a DB-opened, non-streaming call that may be issued between calls after one or more preceding calls have
completed. It has no request payload and no normal result payload. The UDFRunner uses the call to release resources it
still retains from completed calls or nested calls. It sends the normal `CloseCall` only after cleanup has completed; a
`CloseCall` with `Error` reports cleanup failure. A normally closed `cleanup` call leaves the connection available for
later calls, and the DB may issue another cleanup call after a later group of calls.

## Nested Calls

`UDFRunner` may open these nested calls only while a `Run` or Function call is active:

| Call name | Request payload | Result payload |
| --- | --- | --- |
| `get_connection` | `connection_name`: `StringPayload` | `connection_information`: JSON |
| `get_script` | `script_name`: `StringPayload` | `script`: `StringPayload` |

`connection_information` conforms to
[connection_information.schema.json](../../../../../udf-runner-cpp/v2/json_schema/connection_information.schema.json).
See the [connection information example](examples/connection_information.json).

## Deferred Calls

`ExecuteScript` and `execute_query` are not part of the current normative call set. They remain future extensions and
have no payload or data-stream contract in this version.
