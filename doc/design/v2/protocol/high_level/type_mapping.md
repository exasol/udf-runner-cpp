# UDF Protocol v2: High-Level Exasol-to-Arrow Type Mapping

This document defines the high-level Exasol logical type metadata and the default Exasol-to-Arrow mappings for v2 data
streams. The protocol uses a self-owned subset of Arrow's schema model in `udf_protocol.fbs`; it does not import Arrow's
FlatBuffers schema. `Field.custom_metadata` carries Arrow extension annotations and Exasol logical column metadata as
string key/value pairs.

The DB selects the physical Arrow type in `Field.type` and performs conversion between that representation and the
Exasol logical type. The mappings below are defaults; the DB may choose another representation. The runner must use
the supplied schema and may reject a logical/physical type pair it does not support before sending output. A field's
`nullable` flag is independent of its physical type.

In the field metadata examples, `nullable` is the Arrow field nullability flag: `true` permits null values and `false`
states that the field must not contain nulls. It is independent of the selected physical storage type.

The [mapping diagram](type_mapping.svg) summarizes the decision paths below.

## Default Exasol type mappings

`exasol:type` identifies one of Exasol's official type families. `exasol:type_name` is the canonical, complete SQL
declaration, including parameters. The Arrow type in `Field.type` identifies the physical protocol representation;
the table shows the default DB selection, not a required type mapping.

For each Exasol column in an input or output direction, the DB attaches its logical metadata to the corresponding
`DataSchema` field. `Field.name` carries the column name. Use `exasol:type` and `exasol:type_name` for the required
logical type and full declaration. When applicable, use `exasol:size`, `exasol:size_unit`, `exasol:precision`, `exasol:scale`,
`exasol:fractional_second_precision`, `exasol:character_set`, and `exasol:srid`. Values are UTF-8 strings; numeric
values use decimal notation and enum values use the existing canonical tokens. Omit parameters that do not apply to
the logical type. `exasol:max_value_size_bytes` continues to carry the maximum byte length of a binary or string value.
Correlation fields identified by `DataSchema.has_group_id` and `has_row_id` are not Exasol output columns and do not
carry these logical column keys.

| Exasol type family | Arrow-compatible representation | Contract |
| --- | --- | --- |
| `DOUBLE PRECISION` | `FloatingPoint(Double)` | Preserve nullable field semantics. |
| `DECIMAL` | `Decimal(32)`, `Decimal(64)`, or `Decimal(128)` | Select the smallest decimal width that preserves the declared precision and scale. |
| `TIMESTAMP` | `Timestamp(unit, "")` | Select the smallest unit preserving declared precision. |
| `TIMESTAMP WITH LOCAL TIME ZONE` | `Timestamp(unit, "UTC")` | Normalize Exasol's UTC-normalized value for transport. |
| `DATE` | `Date(Day)` | Preserve calendar-day semantics. |
| `CHAR` | `Utf8` | Preserve declared character length and character metadata as Exasol semantics; do not transport padding bytes. |
| `VARCHAR` | `Utf8` | Preserve declared character length and character metadata. |
| `BOOLEAN` | `Bool` | Preserve nullable values. |
| `HASHTYPE` | `FixedSizeBinary` | Preserve declared byte width and transport raw bytes. |
| `GEOMETRY` | `Binary` + `geoarrow.wkb` | Transport WKB and preserve SRID metadata. |
| `INTERVAL YEAR TO MONTH` | Signed `Int32` or `Int64` total-month count + `exasol.interval.year_month` | Use Int32 for precisions 1–8 and Int64 for precision 9. |
| `INTERVAL DAY TO SECOND` | `Interval(MonthDayNano)` | Encode zero months, signed days, and nanoseconds. |

The logical column properties and their API meaning are defined by the [payload contract](payloads.md#call-metadata).

The official Exasol documentation defines each type's SQL syntax, aliases, parameter limits, and default values. This
document defines the default type-family to Arrow mappings and conversion-critical logical parameters. See the
[Exasol data type overview](https://docs.exasol.com/db/latest/sql_references/data_types/datatypesoverview.htm) and
[Exasol data type details](https://docs.exasol.com/db/latest/sql_references/data_types/datatypedetails.htm) for the
complete SQL type definitions.

### Legacy v1 category replacement

The v1 protocol used `DOUBLE`, `INT32`, `INT64`, `NUMERIC`, `TIMESTAMP`, and `STRING` as internal categories, and
`UNSUPPORTED` as an error sentinel. They are not Exasol SQL types and are not valid v2 `type` values. Their v2
replacements are `DOUBLE PRECISION`, `DECIMAL`, `TIMESTAMP` or `TIMESTAMP WITH LOCAL TIME ZONE`, and `CHAR` or
`VARCHAR`. `INT32` and `INT64` may still appear as Arrow physical storage choices for other mappings; they are not
the canonical representation of SQL `DECIMAL`. `UNSUPPORTED` is a conversion failure, never a type.

## Default Exasol SQL mappings

### Numeric values

For a declared `DECIMAL(p,s)`, select the smallest Arrow decimal width that supports the declared precision.

- `DOUBLE PRECISION` maps to `FloatingPoint(Double)`.
- `1 <= p <= 9` maps to `Decimal(32)` with `bit_width = 32`.
- `10 <= p <= 18` maps to `Decimal(64)` with `bit_width = 64`.
- `19 <= p <= 38` maps to `Decimal(128)` with `bit_width = 128`.
- All three mappings preserve `precision = p` and `scale = s`, including scale-zero decimals. Consumers may cast a
  decimal to an integer when appropriate, but observed values never change the protocol representation.
For every decimal field, `0 <= scale <= precision` is required. Decimal conversion is parameter-preserving and
value-preserving within the declared range. The selected decimal width is the smallest width supported by Arrow for
the declared precision.

Example field metadata (the physical type is `Decimal(64, precision=12, scale=2)`):

See the [decimal field metadata example](examples/decimal_field_metadata.json).

### Strings

`CHAR(n)` and `VARCHAR(n)` map to `Utf8`. Preserve the declared character length and `ASCII`/`UTF8` character set
as column metadata. The protocol transports the UTF-8 character value without adding or removing `CHAR` padding
bytes; padding remains an Exasol logical concern. The official Exasol documentation defines the valid lengths and
character-set syntax. Padding is not a reason to use `FixedSizeBinary`, and the mapping does not reinterpret character
data as bytes. An empty Exasol string is `NULL` and therefore follows the nullable-field semantics.

### Date and time

- `DATE` maps to `Date(Day)`.
- `TIMESTAMP(p)` maps to `Timestamp(unit, "")`; the declared fractional precision selects the unit.
- The DB's default timestamp unit selection is: `p = 0` seconds; `1 <= p <= 3` milliseconds; `4 <= p <= 6`
  microseconds; and `7 <= p <= 9` nanoseconds.
- `TIMESTAMP(p) WITH LOCAL TIME ZONE` is normalized to UTC using the session time zone and maps to
  `Timestamp(unit, "UTC")`.

UTC normalization is a semantic normalization, not lossless preservation of the original session-local
representation. Exasol internally stores these values normalized to UTC, while input and output are interpreted in
the session time zone. Timestamp precision is preserved by the unit selection. The Arrow timestamp unit is explicit
and its timezone is optional. See [Exasol data type details](https://docs.exasol.com/db/latest/sql_references/data_types/datatypedetails.htm)
and [the Arrow columnar format](https://arrow.apache.org/docs/format/Columnar.html).

Example field pairing Exasol `TIMESTAMP(9)` metadata with its DB-selected Arrow representation:

```text
Field {
  name: "EVENT_TS",
  type: Timestamp(Nanosecond, ""),
  custom_metadata: [
    ("exasol:type", "TIMESTAMP"),
    ("exasol:type_name", "TIMESTAMP(9)"),
    ("exasol:precision", "9")
  ]
}
```

If the DB selects another supported Arrow representation for this logical type, it changes `Field.type` while keeping
the Exasol metadata. The DB performs the conversion; the runner may reject a representation it does not support.

Example UTC timestamp field:

See the [timestamp field metadata example](examples/timestamp_field_metadata.json).

### HASHTYPE

`HASHTYPE(n BYTE)` maps to `FixedSizeBinary(byte_width = n)`. `HASHTYPE(m BIT)` maps to
`FixedSizeBinary(byte_width = m / 8)`. The declared unit is supplied through `size_unit`; bit declarations must be
byte-aligned and invalid declarations are rejected. The official Exasol documentation defines the valid sizes and
input/display formats.

Exasol accepts hexadecimal, UUID, Base64, and Base64URL strings as SQL input syntax; UUID input is supported only for
`HASHTYPE(16 BYTE)`. Transport raw hash bytes rather than any of those textual forms. The `HASHTYPE_FORMAT` display
setting, including UUID display, does not change the Arrow type.

Example:

See the [HASHTYPE field metadata example](examples/hashtype_field_metadata.json).

See [Exasol HASHTYPE documentation](https://docs.exasol.com/db/latest/sql_references/data_types/datatypedetails.htm?Highlight=hashtype).

### Intervals

`INTERVAL YEAR(p) TO MONTH` maps to a signed integer containing the normalized total number of months, annotated with
`ARROW:extension:name = "exasol.interval.year_month"`. Encode `years * 12 + months`; the integer remains signed so
negative intervals use negative month counts. Use signed `Int32` for declared year precisions 1 through 8 and signed
`Int64` for precision 9:

| Year precision | Maximum absolute month count | Arrow storage |
| --- | ---: | --- |
| `p = 1–8` | `119` to `1,199,999,999` | `Int32` |
| `p = 9` | `11,999,999,999` | `Int64` |

The maximum supported declaration, `999999999` years and `11` months, requires
`999999999 * 12 + 11 = 11999999999` months. It therefore requires signed `Int64`; precisions 1 through 8 use signed
`Int32` storage. The extension metadata describes the logical signed-total-month layout, while the Arrow field type
defines the physical width.

`INTERVAL DAY(lfp) TO SECOND(fsp)` maps to Arrow `Interval(MonthDayNano)`. Encode `months = 0`, the signed day count,
and the time-of-day component as signed nanoseconds.

Encode the source fractional seconds as nanoseconds. If the source accuracy is milliseconds, multiply by
`1,000,000`; if nanosecond accuracy is available, place the nanosecond value directly in the same Arrow type.
This represents the complete day range and future nanosecond precision. Do not convert either interval to a timestamp,
fixed-duration value, text, or generic binary; calendar interval semantics must remain explicit.

Example year-month interval field:

See the [year-month interval field metadata example](examples/year_month_interval_field_metadata.json).

Example day-time interval field:

See the [day-time interval field metadata example](examples/day_time_interval_field_metadata.json).

### GEOMETRY

`GEOMETRY(srid)` uses variable-size Arrow `Binary` storage with GeoArrow's WKB extension. Exasol's supported
geometry objects are `POINT`, `LINESTRING`, `POLYGON`, `MULTIPOINT`, `MULTILINESTRING`, `MULTIPOLYGON`, and
`GEOMETRYCOLLECTION`.

- `ARROW:extension:name` is exactly `geoarrow.wkb`.
- `ARROW:extension:metadata` is UTF-8 JSON.
- For a present, nonzero SRID, the JSON object contains `"crs"` as the SRID text and `"crs_type"` as `"srid"`.
- For an absent or zero SRID, omit CRS metadata. Omit `edges` to select planar/linear edge semantics.
- Do not infer an EPSG authority from an Exasol SRID or force one geometry subtype: one column may contain the
  supported geometry object types listed above.
- WKT may be accepted at the SQL boundary, but WKB is the canonical Arrow transport representation.

Example extension metadata:

See the [GeoArrow extension metadata example](examples/geometry_extension_metadata.json).

See [GeoArrow extension types](https://geoarrow.org/extension-types.html) and [Exasol geometry documentation](https://docs.exasol.com/db/latest/sql_references/data_types/datatypedetails.htm).

## Official Exasol type surface

The complete Exasol SQL type surface considered by this mapping is:

`BOOLEAN`, `DECIMAL(p,s)`, `DOUBLE PRECISION`, `DATE`, `TIMESTAMP(p)`,
`TIMESTAMP(p) WITH LOCAL TIME ZONE`, `INTERVAL YEAR(p) TO MONTH`,
`INTERVAL DAY(lfp) TO SECOND(fsp)`, `GEOMETRY(srid)`, `HASHTYPE(n BYTE)`,
`HASHTYPE(m BIT)`, `CHAR(n)`, and `VARCHAR(n)`.

Both interval mappings preserve the declared leading and fractional-second precision supplied by the dedicated column
properties. The official Exasol documentation defines the valid precision ranges and omitted-parameter behavior.

See the authoritative [Exasol data type overview](https://docs.exasol.com/db/latest/sql_references/data_types/datatypesoverview.htm)
and [data type details](https://docs.exasol.com/db/latest/sql_references/data_types/datatypedetails.htm).

## Unsupported logical/physical pairs and future extensions

An Exasol logical type outside the metadata contract is unsupported. For a represented logical type, the DB may select
an alternate Arrow representation only when it can convert to and from it. The runner validates the supplied pair and
may reject an unsupported physical representation with a descriptive call error before producing output.

The following logical declarations or encodings remain unsupported in this version:

- any Exasol type not represented by the current metadata contract;
- geometry encodings other than the defined WKB representation; and
- hash declarations with invalid or non-byte-aligned widths.

Unsupported declarations must not fall back to `Utf8` or generic `Binary` unless a future mapping explicitly defines the
required metadata. Future defaults may use Arrow interval types, native GeoArrow layouts such as
`geoarrow.point` or `geoarrow.polygon`, and additional Exasol-specific extension types.

## Round-trip classification

| Mapping | Classification | Reason |
| --- | --- | --- |
| `DOUBLE PRECISION`, `DATE`, `CHAR(n)`, `VARCHAR(n)`, `BOOLEAN` | Value-preserving | The Arrow representation preserves the values and declared metadata; `CHAR` padding is not transported separately. |
| `DECIMAL` | Parameter- and value-preserving | The DB default selects the smallest Decimal32/64/128 width from declared precision and scale. |
| `TIMESTAMP(p)` | Precision- and value-preserving | The DB default selects the smallest Arrow unit preserving declared precision. |
| `TIMESTAMP ... WITH LOCAL TIME ZONE` | Value-preserving after UTC normalization | Original session-local representation is not preserved. |
| `HASHTYPE` | Byte-for-byte and width-preserving | Raw bytes and declared width are transported. |
| `GEOMETRY` | Geometry-value preserving, representation-normalized | WKT/engine representation becomes canonical WKB; SRID metadata is retained. |
| `INTERVAL YEAR(p) TO MONTH` | Range-preserving, extension-normalized | A precision-appropriate signed integer preserves the normalized total-month value across the complete Exasol range. |
| `INTERVAL DAY(lfp) TO SECOND(fsp)` | Range- and precision-preserving, representation-normalized | `MonthDayNano` stores zero months, days, and nanoseconds; current millisecond values are scaled to nanoseconds. |
| Unsupported type | Not representable | Schema conversion is rejected. |
