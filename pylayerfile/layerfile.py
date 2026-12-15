import zipfile
import json
import time
import struct
import warnings
import copy
from array import array
from pathlib import Path
from dataclasses import dataclass, field, asdict
from typing import Dict, Any, List, Optional, Sequence, Tuple


# =====================================================================
# Exceptions & Warnings
# =====================================================================
class LayerfileError(Exception):
    """Base exception for Layerfile errors."""
    pass


class LayerfileV1Error(LayerfileError):
    """Raised when attempting to open a v1 SQLite file with the v2 driver."""
    pass


class StakeValidationError(LayerfileError):
    """Raised when a Stake fails schema validation."""
    pass


class StakeInUseError(LayerfileError):
    """Raised when attempting to delete a Stake currently associated with a Layer."""
    pass


class LayerValidationError(LayerfileError):
    """Raised when a Layer or Feature fails schema validation."""
    pass


class MetadataValidationError(LayerfileError):
    """Raised when a Metadata object fails schema or key:value validation."""
    pass


class LayerfileUserWarning(UserWarning):
    """Non-fatal warnings for Layerfile best practices and auto-promotions."""
    pass


# =====================================================================
# Binary Point Cloud Codec (Little-Endian Columnar Format "LYRB" v1)
# =====================================================================
_BIN_MAGIC = b"LYRB"
_BIN_VERSION = 1

VALID_BINARY_COL_TYPES = {"float64", "int64", "uint8", "string", "json"}


def _infer_and_pack_dicts_to_columns(
    points: List[Dict[str, Any]]
) -> Tuple[int, Dict[str, Any], Dict[str, str], Dict[str, Optional[bytearray]]]:
    """
    Converts a list of point dictionaries into typed columnar buffers for binary storage.
    Returns (point_count, columns_data, column_types, validity_masks).
    """
    n = len(points)
    if n == 0:
        return 0, {}, {}, {}

    seen_keys = ["latitude", "longitude"]
    seen_set = {"latitude", "longitude"}
    for idx, pt in enumerate(points):
        if not isinstance(pt, dict):
            raise LayerValidationError(f"Point at index {idx} must be a key:value dictionary.")
        if "latitude" not in pt or "longitude" not in pt:
            raise LayerValidationError(
                f"Point at index {idx} is missing required 'latitude' and/or 'longitude'."
            )
        for k in pt.keys():
            if k not in seen_set:
                seen_set.add(k)
                seen_keys.append(k)

    columns_data: Dict[str, Any] = {}
    column_types: Dict[str, str] = {}
    validity_masks: Dict[str, Optional[bytearray]] = {}

    for key in seen_keys:
        if key in ("latitude", "longitude"):
            arr = array("d", (float(pt[key]) for pt in points))
            if key == "latitude":
                if min(arr) < -90.0 or max(arr) > 90.0:
                    raise LayerValidationError("Latitude out of bounds (-90 to 90).")
            else:
                if min(arr) < -180.0 or max(arr) > 180.0:
                    raise LayerValidationError("Longitude out of bounds (-180 to 180).")
            columns_data[key] = arr
            column_types[key] = "float64"
            validity_masks[key] = None
            continue

        has_missing = False
        all_bool = True
        all_int = True
        all_num = True
        all_str = True
        non_null_found = False

        for pt in points:
            v = pt.get(key, None)
            if v is None:
                has_missing = True
                continue
            non_null_found = True
            t = type(v)
            if t is bool:
                all_int = False
                all_num = False
                all_str = False
            elif t is int:
                all_bool = False
                all_str = False
                if v < -9223372036854775808 or v > 9223372036854775807:
                    all_int = False
            elif t is float:
                all_bool = False
                all_int = False
                all_str = False
            elif t is str:
                all_bool = False
                all_int = False
                all_num = False
            else:
                all_bool = all_int = all_num = all_str = False
                break

        mask = bytearray((n + 7) // 8) if has_missing else None
        if has_missing:
            for i, pt in enumerate(points):
                if pt.get(key, None) is not None:
                    mask[i >> 3] |= (1 << (i & 7))

        if not non_null_found or all_num:
            if non_null_found and all_int:
                col_type = "int64"
                arr = array("q", (int(pt.get(key) or 0) for pt in points))
            else:
                col_type = "float64"
                arr = array("d", (float(pt.get(key) or 0.0) for pt in points))
            columns_data[key] = arr
            column_types[key] = col_type
            validity_masks[key] = mask
        elif all_bool:
            arr = array("B", (1 if pt.get(key) else 0 for pt in points))
            columns_data[key] = arr
            column_types[key] = "uint8"
            validity_masks[key] = mask
        elif all_str:
            columns_data[key] = [pt.get(key) or "" for pt in points]
            column_types[key] = "string"
            validity_masks[key] = mask
        else:
            columns_data[key] = [json.dumps(pt.get(key)) for pt in points]
            column_types[key] = "json"
            validity_masks[key] = mask

    return n, columns_data, column_types, validity_masks


def _encode_column_bytes(
    count: int, col_type: str, col_data: Any, mask: Optional[bytearray]
) -> bytes:
    chunks: List[bytes] = []
    if mask is not None:
        chunks.append(b"\x01")
        chunks.append(bytes(mask))
    else:
        chunks.append(b"\x00")

    if col_type == "float64":
        if isinstance(col_data, (bytes, bytearray, memoryview)):
            raw = bytes(col_data)
            if len(raw) != count * 8:
                raise LayerValidationError("float64 column byte buffer size mismatch.")
            chunks.append(raw)
        else:
            arr = col_data if (isinstance(col_data, array) and col_data.typecode == "d") else array("d", col_data)
            if len(arr) != count:
                raise LayerValidationError("float64 column element count mismatch.")
            if struct.pack("=H", 1) != struct.pack("<H", 1):
                arr = copy.copy(arr)
                arr.byteswap()
            chunks.append(arr.tobytes())

    elif col_type == "int64":
        if isinstance(col_data, (bytes, bytearray, memoryview)):
            raw = bytes(col_data)
            if len(raw) != count * 8:
                raise LayerValidationError("int64 column byte buffer size mismatch.")
            chunks.append(raw)
        else:
            arr = col_data if (isinstance(col_data, array) and col_data.typecode == "q") else array("q", col_data)
            if len(arr) != count:
                raise LayerValidationError("int64 column element count mismatch.")
            if struct.pack("=H", 1) != struct.pack("<H", 1):
                arr = copy.copy(arr)
                arr.byteswap()
            chunks.append(arr.tobytes())

    elif col_type == "uint8":
        if isinstance(col_data, (bytes, bytearray, memoryview)):
            raw = bytes(col_data)
            if len(raw) != count:
                raise LayerValidationError("uint8 column byte buffer size mismatch.")
            chunks.append(raw)
        else:
            arr = col_data if (isinstance(col_data, array) and col_data.typecode == "B") else array("B", col_data)
            if len(arr) != count:
                raise LayerValidationError("uint8 column element count mismatch.")
            chunks.append(arr.tobytes())

    elif col_type in ("string", "json"):
        if len(col_data) != count:
            raise LayerValidationError(f"{col_type} column element count mismatch.")
        for item in col_data:
            s = item if isinstance(item, str) else json.dumps(item)
            encoded = s.encode("utf-8")
            chunks.append(struct.pack("<I", len(encoded)))
            chunks.append(encoded)
    else:
        raise LayerValidationError(f"Unsupported binary column type: '{col_type}'")

    return b"".join(chunks)


def _decode_feature_block_from_buffer(
    buf: memoryview, offset: int, count: int, col_specs: List[Dict[str, str]]
) -> Tuple[Dict[str, Any], Dict[str, str], Dict[str, Optional[bytearray]]]:
    pos = offset
    mask_len = (count + 7) // 8
    is_little_endian = struct.pack("=H", 1) == struct.pack("<H", 1)

    columns_data: Dict[str, Any] = {}
    column_types: Dict[str, str] = {}
    validity_masks: Dict[str, Optional[bytearray]] = {}

    for spec in col_specs:
        name = spec["name"]
        col_type = spec["type"]
        if col_type not in VALID_BINARY_COL_TYPES:
            raise LayerValidationError(f"Unknown binary column type '{col_type}' for column '{name}'.")

        if pos + 1 > len(buf):
            raise LayerfileError("Truncated binary points file while reading column header.")
        has_mask = buf[pos]
        pos += 1

        mask: Optional[bytearray] = None
        if has_mask:
            if pos + mask_len > len(buf):
                raise LayerfileError("Truncated binary points file while reading validity mask.")
            mask = bytearray(buf[pos : pos + mask_len])
            pos += mask_len

        if col_type == "float64":
            byte_len = count * 8
            if pos + byte_len > len(buf):
                raise LayerfileError(f"Truncated binary points file in float64 column '{name}'.")
            arr = array("d")
            arr.frombytes(buf[pos : pos + byte_len])
            if not is_little_endian:
                arr.byteswap()
            pos += byte_len
            columns_data[name] = arr

        elif col_type == "int64":
            byte_len = count * 8
            if pos + byte_len > len(buf):
                raise LayerfileError(f"Truncated binary points file in int64 column '{name}'.")
            arr = array("q")
            arr.frombytes(buf[pos : pos + byte_len])
            if not is_little_endian:
                arr.byteswap()
            pos += byte_len
            columns_data[name] = arr

        elif col_type == "uint8":
            byte_len = count
            if pos + byte_len > len(buf):
                raise LayerfileError(f"Truncated binary points file in uint8 column '{name}'.")
            arr = array("B")
            arr.frombytes(buf[pos : pos + byte_len])
            pos += byte_len
            columns_data[name] = arr

        elif col_type in ("string", "json"):
            items: List[Any] = []
            for i in range(count):
                if pos + 4 > len(buf):
                    raise LayerfileError(f"Truncated binary points file in {col_type} column '{name}'.")
                (slen,) = struct.unpack_from("<I", buf, pos)
                pos += 4
                if pos + slen > len(buf):
                    raise LayerfileError(f"Truncated string data in column '{name}'.")
                raw_str = bytes(buf[pos : pos + slen]).decode("utf-8")
                pos += slen
                if col_type == "json":
                    if mask is not None and not (mask[i >> 3] & (1 << (i & 7))):
                        items.append(None)
                    else:
                        items.append(json.loads(raw_str))
                else:
                    items.append(raw_str)
            columns_data[name] = items

        column_types[name] = col_type
        validity_masks[name] = mask

    return columns_data, column_types, validity_masks


# =====================================================================
# Data Models (Stakes, Features, Layers, Metadata)
# =====================================================================
@dataclass
class Stake:
    """Represents a valid Layerfile v2 Stake object."""
    latitude: float
    longitude: float
    elevation: float
    stake_type: str
    timestamp: int = field(default_factory=lambda: int(time.time()))
    name: Optional[str] = None
    notes: Optional[str] = None
    metadata: Dict[str, Any] = field(default_factory=dict)

    VALID_TYPES = {"hub", "reference"}

    def __post_init__(self):
        self.validate()

    def validate(self):
        if self.stake_type not in self.VALID_TYPES:
            raise StakeValidationError(
                f"Invalid stake_type '{self.stake_type}'. Must be one of: {self.VALID_TYPES}"
            )
        try:
            self.latitude = float(self.latitude)
            self.longitude = float(self.longitude)
            self.elevation = float(self.elevation)
        except (ValueError, TypeError):
            raise StakeValidationError("Latitude, longitude, and elevation must be numeric.")

        if not (-90.0 <= self.latitude <= 90.0):
            raise StakeValidationError(f"Latitude {self.latitude} out of bounds (-90 to 90).")
        if not (-180.0 <= self.longitude <= 180.0):
            raise StakeValidationError(f"Longitude {self.longitude} out of bounds (-180 to 180).")
        if not isinstance(self.timestamp, int) or self.timestamp < 0:
            raise StakeValidationError("Timestamp must be a positive integer (Unix Epoch).")
        if not isinstance(self.metadata, dict):
            raise StakeValidationError("Stake metadata must be a dictionary.")

    def to_dict(self) -> Dict[str, Any]:
        self.validate()
        return asdict(self)

    @classmethod
    def from_dict(cls, data: Dict[str, Any]) -> "Stake":
        required_keys = {"latitude", "longitude", "elevation", "stake_type", "timestamp"}
        missing = required_keys - set(data.keys())
        if missing:
            raise StakeValidationError(f"Stake data is missing required fields: {missing}")
        return cls(
            latitude=data["latitude"],
            longitude=data["longitude"],
            elevation=data["elevation"],
            stake_type=data["stake_type"],
            timestamp=data["timestamp"],
            name=data.get("name"),
            notes=data.get("notes"),
            metadata=data.get("metadata", {}),
        )


class Feature:
    """
    Represents a Feature inside a Layer.
    Supports both traditional JSON point dictionaries and high-speed columnar arrays.
    """
    VALID_CATEGORIES = {"sub-surface", "surface", "supra-surface"}
    PREDEFINED_POINT_ATTRS = {"latitude", "longitude", "elevation", "VDOP", "HDOP", "PDOP", "timestamp"}

    def __init__(
        self,
        category: str,
        feature_type: str = "line",
        points: Optional[List[Dict[str, Any]]] = None,
        data: Optional[Dict[str, Any]] = None,
    ):
        self.category: str = category
        self.feature_type: str = feature_type
        self.data: Dict[str, Any] = data if data is not None else {}

        self._points: Optional[List[Dict[str, Any]]] = list(points) if points is not None else []
        self._columns: Optional[Dict[str, Any]] = None
        self._column_types: Dict[str, str] = {}
        self._validity_masks: Dict[str, Optional[bytearray]] = {}
        self._col_point_count: int = 0

        if points is not None:
            self.validate()
        else:
            self._validate_header_only()

    def _validate_header_only(self):
        if self.category not in self.VALID_CATEGORIES:
            raise LayerValidationError(
                f"Invalid feature category '{self.category}'. Must be one of: {self.VALID_CATEGORIES}"
            )
        if not isinstance(self.feature_type, str) or not self.feature_type.strip():
            raise LayerValidationError("feature_type must be a non-empty string.")
        if not isinstance(self.data, dict):
            raise LayerValidationError("Feature 'data' must be a dictionary.")

    @property
    def point_count(self) -> int:
        if self._points is not None:
            return len(self._points)
        return self._col_point_count

    @property
    def has_columnar_data(self) -> bool:
        return self._columns is not None

    @property
    def points(self) -> List[Dict[str, Any]]:
        if self._points is None:
            self._points = self._materialize_dicts_from_columns()
        return self._points

    @points.setter
    def points(self, value: List[Dict[str, Any]]):
        if not isinstance(value, list):
            raise LayerValidationError("Feature 'points' must be a list of dictionaries.")
        self._points = value
        self._columns = None
        self._column_types = {}
        self._validity_masks = {}
        self._col_point_count = 0

    @property
    def columns(self) -> Dict[str, Any]:
        if self._columns is None:
            pts = self._points or []
            cnt, cols, types, masks = _infer_and_pack_dicts_to_columns(pts)
            self._columns = cols
            self._column_types = types
            self._validity_masks = masks
            self._col_point_count = cnt
        return self._columns

    def get_column(self, name: str) -> Any:
        return self.columns[name]

    def set_columns(
        self,
        latitude: Sequence[float] | bytes | memoryview,
        longitude: Sequence[float] | bytes | memoryview,
        extra_columns: Optional[Dict[str, Tuple[str, Any]]] = None,
    ):
        lat_arr = self._to_typed_array("float64", latitude)
        lon_arr = self._to_typed_array("float64", longitude)

        if len(lat_arr) != len(lon_arr):
            raise LayerValidationError("Latitude and longitude columns must have the exact same length.")

        n = len(lat_arr)
        if n > 0:
            if min(lat_arr) < -90.0 or max(lat_arr) > 90.0:
                raise LayerValidationError("Latitude column contains values out of bounds (-90 to 90).")
            if min(lon_arr) < -180.0 or max(lon_arr) > 180.0:
                raise LayerValidationError("Longitude column contains values out of bounds (-180 to 180).")

        cols: Dict[str, Any] = {"latitude": lat_arr, "longitude": lon_arr}
        types: Dict[str, str] = {"latitude": "float64", "longitude": "float64"}
        masks: Dict[str, Optional[bytearray]] = {"latitude": None, "longitude": None}

        if extra_columns:
            for col_name, spec in extra_columns.items():
                if col_name in ("latitude", "longitude"):
                    continue
                col_type, raw_vals = spec
                if col_type not in VALID_BINARY_COL_TYPES:
                    raise LayerValidationError(
                        f"Invalid column type '{col_type}' for '{col_name}'. Must be in {VALID_BINARY_COL_TYPES}"
                    )
                if col_type in ("float64", "int64", "uint8"):
                    typed_arr = self._to_typed_array(col_type, raw_vals)
                    if len(typed_arr) != n:
                        raise LayerValidationError(f"Column '{col_name}' length ({len(typed_arr)}) != {n}.")
                    cols[col_name] = typed_arr
                else:
                    lst = list(raw_vals)
                    if len(lst) != n:
                        raise LayerValidationError(f"Column '{col_name}' length ({len(lst)}) != {n}.")
                    cols[col_name] = lst
                types[col_name] = col_type
                masks[col_name] = None

        self._columns = cols
        self._column_types = types
        self._validity_masks = masks
        self._col_point_count = n
        self._points = None

    def convert_to_binary(self):
        """Converts point storage to high-speed columnar binary buffers."""
        if self._columns is None:
            pts = self._points or []
            cnt, cols, types, masks = _infer_and_pack_dicts_to_columns(pts)
            self._columns = cols
            self._column_types = types
            self._validity_masks = masks
            self._col_point_count = cnt
        self._points = None

    def convert_to_json(self):
        """Converts point storage to human-readable JSON point dictionaries."""
        if self._points is None:
            self._points = self._materialize_dicts_from_columns()
        self._columns = None
        self._column_types = {}
        self._validity_masks = {}
        self._col_point_count = 0

    @staticmethod
    def _to_typed_array(col_type: str, data: Any) -> array:
        typecode = {"float64": "d", "int64": "q", "uint8": "B"}[col_type]
        if isinstance(data, array) and data.typecode == typecode:
            return data
        if hasattr(data, "tobytes") and hasattr(data, "dtype"):
            arr = array(typecode)
            arr.frombytes(data.tobytes())
            return arr
        if isinstance(data, (bytes, bytearray, memoryview)):
            arr = array(typecode)
            arr.frombytes(data)
            return arr
        return array(typecode, data)

    def _materialize_dicts_from_columns(self) -> List[Dict[str, Any]]:
        if not self._columns or self._col_point_count == 0:
            return []
        n = self._col_point_count
        keys = list(self._columns.keys())
        cols = [self._columns[k] for k in keys]
        types = [self._column_types[k] for k in keys]
        masks = [self._validity_masks.get(k) for k in keys]

        result: List[Dict[str, Any]] = []
        for i in range(n):
            pt: Dict[str, Any] = {}
            for k, col, ctype, mask in zip(keys, cols, types, masks):
                if mask is not None and not (mask[i >> 3] & (1 << (i & 7))):
                    continue
                val = col[i]
                if ctype == "uint8":
                    val = bool(val)
                pt[k] = val
            result.append(pt)
        return result

    @staticmethod
    def _validate_point(pt: Dict[str, Any], idx: int = 0):
        if not isinstance(pt, dict):
            raise LayerValidationError(f"Point at index {idx} must be a key:value dictionary.")
        if "latitude" not in pt or "longitude" not in pt:
            raise LayerValidationError(
                f"Point at index {idx} is missing required 'latitude' and/or 'longitude' attributes."
            )
        try:
            lat = float(pt["latitude"])
            lon = float(pt["longitude"])
        except (ValueError, TypeError):
            raise LayerValidationError(f"Point at index {idx} has non-numeric latitude/longitude.")

        if not (-90.0 <= lat <= 90.0) or not (-180.0 <= lon <= 180.0):
            raise LayerValidationError(f"Point at index {idx} coordinates out of bounds.")

    def add_point(self, latitude: float, longitude: float, **attributes):
        pt = {"latitude": float(latitude), "longitude": float(longitude)}
        pt.update(attributes)
        self._validate_point(pt, self.point_count)
        pts = self.points
        pts.append(pt)
        self._columns = None

    def validate(self):
        self._validate_header_only()
        if self.feature_type == "line" and self.point_count == 0:
            raise LayerValidationError("A 'line' feature must contain at least one point.")

        if self._points is not None:
            for idx, pt in enumerate(self._points):
                self._validate_point(pt, idx)
        elif self._columns is not None:
            if "latitude" not in self._columns or "longitude" not in self._columns:
                raise LayerValidationError("Columnar feature is missing 'latitude' or 'longitude' column.")

    def _pack_binary_block(self, start_offset: int) -> Tuple[Dict[str, Any], bytes]:
        self.validate()
        if self._points is not None:
            cnt, cols, types, masks = _infer_and_pack_dicts_to_columns(self._points)
        elif self._columns is not None:
            cnt = self._col_point_count
            cols = self._columns
            types = self._column_types
            masks = self._validity_masks
        else:
            cnt, cols, types, masks = 0, {}, {}, {}

        col_descriptors: List[Dict[str, str]] = []
        block_chunks: List[bytes] = []

        for col_name, col_data in cols.items():
            col_type = types[col_name]
            mask = masks.get(col_name)
            col_descriptors.append({"name": col_name, "type": col_type})
            if cnt > 0:
                block_chunks.append(_encode_column_bytes(cnt, col_type, col_data, mask))

        raw_block = b"".join(block_chunks)
        descriptor = {
            "offset": start_offset,
            "count": cnt,
            "byte_length": len(raw_block),
            "columns": col_descriptors,
        }
        return descriptor, raw_block

    def to_dict(self, binary_descriptor: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
        self.validate()
        out: Dict[str, Any] = {
            "category": self.category,
            "feature_type": self.feature_type,
        }
        if binary_descriptor is not None:
            out["binary_points"] = binary_descriptor
        else:
            out["points"] = self.points
        out["data"] = self.data
        return out

    @classmethod
    def from_dict(
        cls, data: Dict[str, Any], binary_buffer: Optional[memoryview] = None
    ) -> "Feature":
        if "category" not in data or "feature_type" not in data:
            raise LayerValidationError("Feature is missing 'category' or 'feature_type'.")

        if "binary_points" in data and data["binary_points"] is not None:
            if binary_buffer is None:
                raise LayerfileError(
                    "Feature specifies 'binary_points', but companion '<layer_id>_points.bin' is missing."
                )
            bp = data["binary_points"]
            offset = int(bp["offset"])
            count = int(bp["count"])
            col_specs = bp.get("columns", [])

            feat = cls(
                category=data["category"],
                feature_type=data["feature_type"],
                points=None,
                data=data.get("data", {}),
            )
            if count > 0:
                cols, types, masks = _decode_feature_block_from_buffer(
                    binary_buffer, offset, count, col_specs
                )
                if "latitude" not in cols or "longitude" not in cols:
                    raise LayerValidationError("Binary point block missing 'latitude' or 'longitude'.")
                if min(cols["latitude"]) < -90.0 or max(cols["latitude"]) > 90.0:
                    raise LayerValidationError("Binary latitude column out of bounds (-90 to 90).")
                if min(cols["longitude"]) < -180.0 or max(cols["longitude"]) > 180.0:
                    raise LayerValidationError("Binary longitude column out of bounds (-180 to 180).")
                feat._columns = cols
                feat._column_types = types
                feat._validity_masks = masks
                feat._col_point_count = count
                feat._points = None
            else:
                feat._points = []

            if feat.feature_type == "line" and feat.point_count == 0:
                raise LayerValidationError("A 'line' feature must contain at least one point.")
            return feat

        return cls(
            category=data["category"],
            feature_type=data["feature_type"],
            points=data.get("points", []),
            data=data.get("data", {}),
        )


@dataclass
class Layer:
    """
    Represents a Layerfile v2 Layer containing multiple Features.
    Set `use_binary_points=True` to store all feature points in `layers/<layer_id>_points.bin`
    for high-speed binary I/O, or `False` for traditional pure-JSON storage.
    """
    stake_id: str
    name: Optional[str] = None
    timestamp: int = field(default_factory=lambda: int(time.time()))
    features: Dict[str, Feature] = field(default_factory=dict)
    metadata: Dict[str, Any] = field(default_factory=dict)
    use_binary_points: bool = False

    def __post_init__(self):
        self.validate()

    def add_feature(self, feature_id: str, feature: Feature):
        if not isinstance(feature, Feature):
            raise TypeError("Expected a Feature instance.")
        feature.validate()
        self.features[feature_id] = feature
        self.timestamp = int(time.time())
        self.check_category_composition()

    def convert_to_binary(self):
        """Converts all features in this layer to columnar binary representation and sets use_binary_points=True."""
        for feat in self.features.values():
            feat.convert_to_binary()
        self.use_binary_points = True
        self.timestamp = int(time.time())

    def convert_to_json(self):
        """Converts all features in this layer to human-readable JSON dictionaries and sets use_binary_points=False."""
        for feat in self.features.values():
            feat.convert_to_json()
        self.use_binary_points = False
        self.timestamp = int(time.time())

    def check_category_composition(self):
        categories = {f.category for f in self.features.values()}
        if "sub-surface" in categories and "surface" not in categories:
            warnings.warn(
                f"Layer '{self.name or 'Unnamed'}' contains a 'sub-surface' feature "
                "but no 'surface' feature.",
                LayerfileUserWarning,
                stacklevel=2,
            )
        if "supra-surface" in categories and "surface" not in categories:
            warnings.warn(
                f"Layer '{self.name or 'Unnamed'}' contains a 'supra-surface' feature "
                "but no 'surface' feature.",
                LayerfileUserWarning,
                stacklevel=2,
            )

    def validate(self):
        if not isinstance(self.stake_id, str) or not self.stake_id.strip():
            raise LayerValidationError("Layer must have a valid 'stake_id' string.")

        for f_id, feat in list(self.features.items()):
            if isinstance(feat, dict):
                self.features[f_id] = Feature.from_dict(feat)
            elif isinstance(feat, Feature):
                feat.validate()
            else:
                raise LayerValidationError(f"Invalid feature object for ID '{f_id}'.")

    def to_dict(self) -> Dict[str, Any]:
        self.validate()
        self.check_category_composition()
        return {
            "stake_id": self.stake_id,
            "name": self.name,
            "timestamp": self.timestamp,
            "metadata": self.metadata,
            "features": {f_id: feat.to_dict() for f_id, feat in self.features.items()},
        }

    def to_json_and_binary(self, binary_internal_path: str) -> Tuple[Dict[str, Any], bytes]:
        self.validate()
        self.check_category_composition()

        header = struct.pack("<4sII", _BIN_MAGIC, _BIN_VERSION, len(self.features))
        chunks: List[bytes] = [header]
        current_offset = len(header)

        features_dict: Dict[str, Any] = {}
        for f_id, feat in self.features.items():
            descriptor, raw_block = feat._pack_binary_block(current_offset)
            chunks.append(raw_block)
            current_offset += len(raw_block)
            features_dict[f_id] = feat.to_dict(binary_descriptor=descriptor)

        layer_dict = {
            "stake_id": self.stake_id,
            "name": self.name,
            "timestamp": self.timestamp,
            "points_binary_file": binary_internal_path,
            "metadata": self.metadata,
            "features": features_dict,
        }
        return layer_dict, b"".join(chunks)

    @classmethod
    def from_dict(cls, data: Dict[str, Any], binary_blob: Optional[bytes] = None) -> "Layer":
        if "stake_id" not in data:
            raise LayerValidationError("Layer data is missing required 'stake_id'.")

        uses_bin = bool(data.get("points_binary_file")) or any(
            isinstance(f_val, dict) and "binary_points" in f_val
            for f_val in data.get("features", {}).values()
        )

        mem_view: Optional[memoryview] = None
        if uses_bin:
            if binary_blob is None:
                raise LayerfileError(
                    f"Layer requires binary points file '{data.get('points_binary_file')}', "
                    "but no binary payload was provided."
                )
            if len(binary_blob) < 12:
                raise LayerfileError("Corrupted binary points file: Header shorter than 12 bytes.")
            magic, ver, _ = struct.unpack_from("<4sII", binary_blob, 0)
            if magic != _BIN_MAGIC:
                raise LayerfileError("Corrupted binary points file: Invalid magic header (expected 'LYRB').")
            if ver != _BIN_VERSION:
                raise LayerfileError(f"Unsupported binary points format version: {ver}")
            mem_view = memoryview(binary_blob)

        raw_features = data.get("features", {})
        parsed_features = {
            f_id: Feature.from_dict(f_data, binary_buffer=mem_view)
            for f_id, f_data in raw_features.items()
        }
        return cls(
            stake_id=data["stake_id"],
            name=data.get("name"),
            timestamp=data.get("timestamp", int(time.time())),
            features=parsed_features,
            metadata=data.get("metadata", {}),
            use_binary_points=uses_bin,
        )


@dataclass
class Metadata:
    """
    Represents one of potentially many Layerfile v2 Metadata objects.
    Requires an 'object_name' to differentiate it from other metadata files.
    """
    object_name: str
    data: Dict[str, Any] = field(default_factory=dict)

    def __init__(self, object_name: str, data: Optional[Dict[str, Any]] = None, **kwargs):
        self.object_name = object_name
        combined: Dict[str, Any] = {}
        if data is not None:
            if not isinstance(data, dict):
                raise MetadataValidationError("Metadata 'data' must be a key:value dictionary.")
            combined.update(data)
        combined.update(kwargs)

        if "object_name" in combined:
            del combined["object_name"]

        self.data = combined
        self.validate()

    def validate(self):
        if not isinstance(self.object_name, str) or not self.object_name.strip():
            raise MetadataValidationError(
                "Metadata must have a non-empty string 'object_name' to differentiate it."
            )
        if not isinstance(self.data, dict):
            raise MetadataValidationError("Metadata container must be a key:value dictionary (JSON object).")

        for k in self.data.keys():
            if not isinstance(k, str):
                raise MetadataValidationError(f"All metadata keys must be strings. Invalid key: {k!r}")

        try:
            json.dumps(self.data)
        except (TypeError, OverflowError) as e:
            raise MetadataValidationError(f"Metadata contains non-JSON-serializable values: {e}")

    def __getitem__(self, key: str) -> Any:
        if key == "object_name":
            return self.object_name
        return self.data[key]

    def __setitem__(self, key: str, value: Any):
        if not isinstance(key, str):
            raise MetadataValidationError("Metadata key must be a string.")
        if key == "object_name":
            self.object_name = value
        else:
            self.data[key] = value
        self.validate()

    def __delitem__(self, key: str):
        if key == "object_name":
            raise MetadataValidationError("Cannot delete required 'object_name' from Metadata.")
        del self.data[key]

    def __contains__(self, key: str) -> bool:
        return key == "object_name" or key in self.data

    def get(self, key: str, default: Any = None) -> Any:
        if key == "object_name":
            return self.object_name
        return self.data.get(key, default)

    def update(self, other: Dict[str, Any] = None, **kwargs):
        combined = {}
        if other:
            combined.update(other)
        combined.update(kwargs)
        if "object_name" in combined:
            self.object_name = combined.pop("object_name")
        self.data.update(combined)
        self.validate()

    def to_dict(self) -> Dict[str, Any]:
        self.validate()
        out = {"object_name": self.object_name}
        out.update(copy.deepcopy(self.data))
        return out

    @classmethod
    def from_dict(cls, raw_data: Dict[str, Any]) -> "Metadata":
        if not isinstance(raw_data, dict):
            raise MetadataValidationError("Metadata JSON root must be a key:value object (dictionary).")
        if "object_name" not in raw_data:
            raise MetadataValidationError("Metadata object is missing required 'object_name' field.")

        data_copy = copy.deepcopy(raw_data)
        obj_name = data_copy.pop("object_name")
        return cls(object_name=obj_name, data=data_copy)


# =====================================================================
# Main Layerfile Driver
# =====================================================================
class Layerfile:
    VALID_OBJECT_TYPES = {"layers", "stakes", "metadata"}
    MANIFEST_NAME = "in.txt"

    def __init__(self, filepath: str | Path, project_name: str = "Untitled Project"):
        self.filepath = Path(filepath)
        if self.filepath.suffix != ".lyr":
            raise ValueError("Layerfile must have a '.lyr' extension.")

        self.project_name = project_name
        self.version = 2
        self.timestamp = int(time.time())

        self._stakes: Dict[str, Stake] = {}
        self._layers: Dict[str, Layer] = {}
        self._metadata: Dict[str, Metadata] = {}

        if self.filepath.exists():
            self._load()

    def _check_if_v1(self):
        with open(self.filepath, "rb") as f:
            header = f.read(16)
        if header.startswith(b"SQLite format 3"):
            raise LayerfileV1Error(
                f"'{self.filepath.name}' is a Layerfile v1 (SQLite) database. "
                "Please use the v1 driver or a migration tool."
            )

    def _load(self):
        self._check_if_v1()

        if not zipfile.is_zipfile(self.filepath):
            raise LayerfileError(f"'{self.filepath.name}' is not a valid v2 archive.")

        with zipfile.ZipFile(self.filepath, "r") as zf:
            namelist_set = set(zf.namelist())
            if self.MANIFEST_NAME not in namelist_set:
                raise LayerfileError(f"Invalid Layerfile: Missing '{self.MANIFEST_NAME}'.")

            try:
                manifest_raw = zf.read(self.MANIFEST_NAME).decode("utf-8")
                manifest = json.loads(manifest_raw)
            except Exception as e:
                raise LayerfileError(f"Corrupted '{self.MANIFEST_NAME}': {e}")

            self.project_name = manifest.get("project_name", "Untitled")
            self.version = manifest.get("version", 2)
            self.timestamp = manifest.get("timestamp", 0)

            if self.version != 2:
                raise LayerfileError(f"Unsupported version: {self.version}")

            objects_registry = manifest.get("objects", {})
            for obj_type in objects_registry.keys():
                if obj_type not in self.VALID_OBJECT_TYPES:
                    raise LayerfileError(f"Unknown object type '{obj_type}' in {self.MANIFEST_NAME}")

            # 1. Load Stakes
            for stake_id, entry in objects_registry.get("stakes", {}).items():
                internal_path = entry["json"] if isinstance(entry, dict) else entry
                if internal_path not in namelist_set:
                    raise LayerfileError(
                        f"Manifest lists '{internal_path}', but it is missing from the archive."
                    )
                parsed_json = json.loads(zf.read(internal_path).decode("utf-8"))
                self._stakes[stake_id] = Stake.from_dict(parsed_json)

            # 2. Load Layers
            for layer_id, entry in objects_registry.get("layers", {}).items():
                if isinstance(entry, dict):
                    internal_path = entry["json"]
                    manifest_bin_path = entry.get("points_bin")
                else:
                    internal_path = entry
                    manifest_bin_path = None

                if internal_path not in namelist_set:
                    raise LayerfileError(
                        f"Manifest lists '{internal_path}', but it is missing from the archive."
                    )
                parsed_json = json.loads(zf.read(internal_path).decode("utf-8"))

                bin_path = (
                    parsed_json.get("points_binary_file")
                    or manifest_bin_path
                    or f"layers/{layer_id}_points.bin"
                )
                uses_bin = bool(parsed_json.get("points_binary_file")) or any(
                    isinstance(fv, dict) and "binary_points" in fv
                    for fv in parsed_json.get("features", {}).values()
                )

                bin_blob: Optional[bytes] = None
                if uses_bin:
                    if bin_path not in namelist_set:
                        raise LayerfileError(
                            f"Layer '{layer_id}' references binary points file '{bin_path}', "
                            "but it is missing from the archive."
                        )
                    bin_blob = zf.read(bin_path)

                self._layers[layer_id] = Layer.from_dict(parsed_json, binary_blob=bin_blob)

            # 3. Load Metadata
            for meta_id, entry in objects_registry.get("metadata", {}).items():
                internal_path = entry["json"] if isinstance(entry, dict) else entry
                if internal_path not in namelist_set:
                    raise LayerfileError(
                        f"Manifest lists '{internal_path}', but it is missing from the archive."
                    )
                parsed_json = json.loads(zf.read(internal_path).decode("utf-8"))
                self._metadata[meta_id] = Metadata.from_dict(parsed_json)

    # -------------------------------------------------------------------------
    # Bidirectional Point Conversion Functions
    # -------------------------------------------------------------------------
    def convert_layer_to_binary(self, layer_id: str):
        """Converts a specific layer's points into high-speed columnar binary storage."""
        layer = self.get_layer(layer_id)
        layer.convert_to_binary()
        self.timestamp = int(time.time())

    def convert_layer_to_json(self, layer_id: str):
        """Converts a specific layer's points into human-readable JSON storage."""
        layer = self.get_layer(layer_id)
        layer.convert_to_json()
        self.timestamp = int(time.time())

    def convert_all_layers_to_binary(self):
        """Converts all layers in the project to binary point storage."""
        for layer in self._layers.values():
            layer.convert_to_binary()
        self.timestamp = int(time.time())

    def convert_all_layers_to_json(self):
        """Converts all layers in the project to JSON point storage."""
        for layer in self._layers.values():
            layer.convert_to_json()
        self.timestamp = int(time.time())

    # -------------------------------------------------------------------------
    # Stake Management & Relational Integrity
    # -------------------------------------------------------------------------
    def add_stake(self, stake_id: str, stake: Stake):
        if not isinstance(stake, Stake):
            raise TypeError("Expected a 'Stake' instance.")
        stake.validate()
        self._stakes[stake_id] = copy.deepcopy(stake)
        self.timestamp = int(time.time())

    def get_stake(self, stake_id: str) -> Stake:
        if stake_id not in self._stakes:
            raise KeyError(f"No stakes found with ID '{stake_id}'.")
        return copy.deepcopy(self._stakes[stake_id])

    def remove_stake(self, stake_id: str):
        if stake_id not in self._stakes:
            raise KeyError(f"No stake found with ID '{stake_id}'.")

        dependent_layers = [
            layer_id for layer_id, layer in self._layers.items() if layer.stake_id == stake_id
        ]
        if dependent_layers:
            raise StakeInUseError(
                f"Cannot delete stake '{stake_id}' because it is currently the point of "
                f"reference for layer(s): {dependent_layers}. Reassign the layer(s) to "
                "a different stake first."
            )

        del self._stakes[stake_id]
        self.timestamp = int(time.time())

    def _resolve_layer_stake(self, stake_id: str) -> str:
        if stake_id not in self._stakes:
            raise LayerValidationError(
                f"Cannot associate layer with stake '{stake_id}': Stake does not exist in Layerfile."
            )

        stake_obj = self._stakes[stake_id]
        if stake_obj.stake_type == "reference":
            new_hub_id = f"{stake_id}_hub"
            counter = 1
            while new_hub_id in self._stakes:
                new_hub_id = f"{stake_id}_hub_{counter}"
                counter += 1

            warnings.warn(
                f"Reference stake '{stake_id}' was selected as a layer point of reference. "
                f"Automatically generating an identical hub stake with ID '{new_hub_id}'.",
                LayerfileUserWarning,
                stacklevel=3,
            )

            hub_copy = copy.deepcopy(stake_obj)
            hub_copy.stake_type = "hub"
            if hub_copy.name:
                hub_copy.name = f"{hub_copy.name} (Promoted Hub)"

            self.add_stake(new_hub_id, hub_copy)
            return new_hub_id

        return stake_id

    # -------------------------------------------------------------------------
    # Layer Management
    # -------------------------------------------------------------------------
    def add_layer(
        self, layer_id: str, layer: Layer, use_binary_points: Optional[bool] = None
    ):
        if not isinstance(layer, Layer):
            raise TypeError("Expected a 'Layer' instance.")

        layer.validate()
        layer.check_category_composition()
        resolved_stake_id = self._resolve_layer_stake(layer.stake_id)
        layer.stake_id = resolved_stake_id

        if use_binary_points is not None:
            if use_binary_points:
                layer.convert_to_binary()
            else:
                layer.convert_to_json()

        self._layers[layer_id] = layer
        self.timestamp = int(time.time())

    def get_layer(self, layer_id: str) -> Layer:
        if layer_id not in self._layers:
            raise KeyError(f"No layers found with ID '{layer_id}'.")
        return self._layers[layer_id]

    def set_layer_binary_mode(self, layer_id: str, use_binary_points: bool):
        layer = self.get_layer(layer_id)
        if use_binary_points:
            layer.convert_to_binary()
        else:
            layer.convert_to_json()
        self.timestamp = int(time.time())

    def change_layer_stake(
        self, layer_id: str, new_stake_id: str, copy_existing: bool = False
    ) -> str:
        layer = self.get_layer(layer_id)

        if copy_existing:
            if new_stake_id in self._stakes:
                raise ValueError(f"Stake ID '{new_stake_id}' already exists.")
            current_stake = self.get_stake(layer.stake_id)
            self.add_stake(new_stake_id, current_stake)
            resolved_id = new_stake_id
        else:
            resolved_id = self._resolve_layer_stake(new_stake_id)

        layer.stake_id = resolved_id
        self.timestamp = int(time.time())
        return resolved_id

    # -------------------------------------------------------------------------
    # Metadata Management
    # -------------------------------------------------------------------------
    def add_metadata(self, metadata_id: str, metadata: Metadata | Dict[str, Any]):
        if isinstance(metadata, dict):
            metadata = Metadata.from_dict(metadata)
        elif not isinstance(metadata, Metadata):
            raise TypeError("Expected a 'Metadata' instance or a dictionary.")
        metadata.validate()
        self._metadata[metadata_id] = copy.deepcopy(metadata)
        self.timestamp = int(time.time())

    def get_metadata(self, metadata_id: str) -> Metadata:
        if metadata_id not in self._metadata:
            raise KeyError(f"No metadata found with ID '{metadata_id}'.")
        return copy.deepcopy(self._metadata[metadata_id])

    def list_metadata_names(self) -> Dict[str, str]:
        return {m_id: meta.object_name for m_id, meta in self._metadata.items()}

    def remove_metadata(self, metadata_id: str):
        if metadata_id not in self._metadata:
            raise KeyError(f"No metadata found with ID '{metadata_id}'.")
        del self._metadata[metadata_id]
        self.timestamp = int(time.time())

    # -------------------------------------------------------------------------
    # Generic Object Methods
    # -------------------------------------------------------------------------
    def add_object(self, obj_type: str, obj_id: str, data: Dict[str, Any]):
        if obj_type not in self.VALID_OBJECT_TYPES:
            raise ValueError(f"Invalid object type. Must be one of: {self.VALID_OBJECT_TYPES}")

        if obj_type == "stakes":
            self.add_stake(obj_id, Stake.from_dict(data))
        elif obj_type == "layers":
            self.add_layer(obj_id, Layer.from_dict(data))
        elif obj_type == "metadata":
            self.add_metadata(obj_id, Metadata.from_dict(data))

    def get_object(self, obj_type: str, obj_id: str) -> Dict[str, Any]:
        if obj_type not in self.VALID_OBJECT_TYPES:
            raise ValueError(f"Invalid object type. Must be one of: {self.VALID_OBJECT_TYPES}")
        if obj_type == "stakes":
            return self.get_stake(obj_id).to_dict()
        if obj_type == "layers":
            return self.get_layer(obj_id).to_dict()
        return self.get_metadata(obj_id).to_dict()

    def remove_object(self, obj_type: str, obj_id: str):
        if obj_type == "stakes":
            self.remove_stake(obj_id)
        elif obj_type == "metadata":
            self.remove_metadata(obj_id)
        elif obj_type == "layers":
            if obj_id in self._layers:
                del self._layers[obj_id]
                self.timestamp = int(time.time())
        else:
            raise ValueError(f"Invalid object type: {obj_type}")

    def list_objects(self, obj_type: str = None) -> Dict[str, List[str]] | List[str]:
        mapping = {
            "layers": list(self._layers.keys()),
            "stakes": list(self._stakes.keys()),
            "metadata": list(self._metadata.keys()),
        }
        if obj_type:
            if obj_type not in self.VALID_OBJECT_TYPES:
                raise ValueError(f"Invalid object type: {obj_type}")
            return mapping[obj_type]
        return mapping

    def save(self):
        """
        Compiles the in-memory data and writes the .lyr zip file to disk.
        Layers with `use_binary_points=True` write `layers/<id>.json` and `layers/<id>_points.bin`.
        Layers with `use_binary_points=False` write pure-JSON `layers/<id>.json`.
        """
        self.timestamp = int(time.time())

        manifest: Dict[str, Any] = {
            "project_name": self.project_name,
            "version": self.version,
            "timestamp": self.timestamp,
            "objects": {obj_type: {} for obj_type in self.VALID_OBJECT_TYPES},
        }
        binary_files_manifest: Dict[str, str] = {}

        with zipfile.ZipFile(self.filepath, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            # 1. Write Stakes
            for stake_id, stake in self._stakes.items():
                internal_path = f"stakes/{stake_id}.json"
                manifest["objects"]["stakes"][stake_id] = internal_path
                zf.writestr(internal_path, json.dumps(stake.to_dict(), indent=4).encode("utf-8"))

            # 2. Write Layers
            for layer_id, layer in self._layers.items():
                json_path = f"layers/{layer_id}.json"
                manifest["objects"]["layers"][layer_id] = json_path

                if layer.use_binary_points:
                    bin_path = f"layers/{layer_id}_points.bin"
                    layer_dict, bin_bytes = layer.to_json_and_binary(bin_path)
                    zf.writestr(json_path, json.dumps(layer_dict, indent=4).encode("utf-8"))
                    zf.writestr(bin_path, bin_bytes)
                    binary_files_manifest[layer_id] = bin_path
                else:
                    zf.writestr(json_path, json.dumps(layer.to_dict(), indent=4).encode("utf-8"))

            # 3. Write Metadata
            for meta_id, meta in self._metadata.items():
                internal_path = f"metadata/{meta_id}.json"
                manifest["objects"]["metadata"][meta_id] = internal_path
                zf.writestr(internal_path, json.dumps(meta.to_dict(), indent=4).encode("utf-8"))

            if binary_files_manifest:
                manifest["layer_binary_files"] = binary_files_manifest

            # 4. Write Manifest (in.txt)
            zf.writestr(self.MANIFEST_NAME, json.dumps(manifest, indent=4).encode("utf-8"))

    def __repr__(self):
        return (
            f"<Layerfile v{self.version} '{self.project_name}' | "
            f"Layers: {len(self._layers)}, Stakes: {len(self._stakes)}, "
            f"Metadata: {len(self._metadata)}>"
        )
