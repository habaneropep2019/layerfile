import zipfile
import json
import time
import warnings
import copy
from pathlib import Path
from dataclasses import dataclass, field, asdict
from typing import Dict, Any, List, Optional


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
    def from_dict(cls, data: Dict[str, Any]) -> 'Stake':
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
            metadata=data.get("metadata", {})
        )


@dataclass
class Feature:
    """Represents a Feature inside a Layer."""
    category: str
    feature_type: str = "line"
    points: List[Dict[str, Any]] = field(default_factory=list)
    data: Dict[str, Any] = field(default_factory=dict)

    VALID_CATEGORIES = {"sub-surface", "surface", "supra-surface"}
    PREDEFINED_POINT_ATTRS = {"latitude", "longitude", "elevation", "VDOP", "HDOP", "PDOP", "timestamp"}

    def __post_init__(self):
        self.validate()

    def validate(self):
        if self.category not in self.VALID_CATEGORIES:
            raise LayerValidationError(
                f"Invalid feature category '{self.category}'. Must be one of: {self.VALID_CATEGORIES}"
            )
        if not isinstance(self.feature_type, str) or not self.feature_type.strip():
            raise LayerValidationError("feature_type must be a non-empty string.")

        if not isinstance(self.points, list):
            raise LayerValidationError("Feature 'points' must be a list of dictionaries.")

        if self.feature_type == "line" and len(self.points) == 0:
            raise LayerValidationError("A 'line' feature must contain at least one point.")

        for idx, pt in enumerate(self.points):
            self._validate_point(pt, idx)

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
        """Helper to append a validated point with arbitrary key:value attributes."""
        pt = {"latitude": float(latitude), "longitude": float(longitude)}
        pt.update(attributes)
        self._validate_point(pt, len(self.points))
        self.points.append(pt)

    def to_dict(self) -> Dict[str, Any]:
        self.validate()
        return asdict(self)

    @classmethod
    def from_dict(cls, data: Dict[str, Any]) -> 'Feature':
        if "category" not in data or "feature_type" not in data:
            raise LayerValidationError("Feature is missing 'category' or 'feature_type'.")
        return cls(
            category=data["category"],
            feature_type=data["feature_type"],
            points=data.get("points", []),
            data=data.get("data", {})
        )


@dataclass
class Layer:
    """Represents a Layerfile v2 Layer containing multiple Features."""
    stake_id: str
    name: Optional[str] = None
    timestamp: int = field(default_factory=lambda: int(time.time()))
    features: Dict[str, Feature] = field(default_factory=dict)
    metadata: Dict[str, Any] = field(default_factory=dict)

    def __post_init__(self):
        self.validate()

    def add_feature(self, feature_id: str, feature: Feature):
        if not isinstance(feature, Feature):
            raise TypeError("Expected a Feature instance.")
        feature.validate()
        self.features[feature_id] = feature
        self.timestamp = int(time.time())
        self.check_category_composition()

    def check_category_composition(self):
        """
        Warns (does not enforce) if sub-surface or supra-surface features exist
        without a corresponding surface feature in the layer.
        """
        categories = {f.category for f in self.features.values()}
        if "sub-surface" in categories and "surface" not in categories:
            warnings.warn(
                f"Layer '{self.name or 'Unnamed'}' contains a 'sub-surface' feature "
                "but no 'surface' feature.",
                LayerfileUserWarning,
                stacklevel=2
            )
        if "supra-surface" in categories and "surface" not in categories:
            warnings.warn(
                f"Layer '{self.name or 'Unnamed'}' contains a 'supra-surface' feature "
                "but no 'surface' feature.",
                LayerfileUserWarning,
                stacklevel=2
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
            "features": {f_id: feat.to_dict() for f_id, feat in self.features.items()}
        }

    @classmethod
    def from_dict(cls, data: Dict[str, Any]) -> 'Layer':
        if "stake_id" not in data:
            raise LayerValidationError("Layer data is missing required 'stake_id'.")

        raw_features = data.get("features", {})
        parsed_features = {
            f_id: Feature.from_dict(f_data) for f_id, f_data in raw_features.items()
        }
        return cls(
            stake_id=data["stake_id"],
            name=data.get("name"),
            timestamp=data.get("timestamp", int(time.time())),
            features=parsed_features,
            metadata=data.get("metadata", {})
        )


@dataclass
class Metadata:
    """
    Represents one of potentially many Layerfile v2 Metadata objects.
    Requires an 'object_name' to differentiate it from other metadata files,
    alongside arbitrary generic key:value data.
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

        # Prevent duplicate/conflicting 'object_name' inside the generic data dictionary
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
        """Serializes the Metadata object with 'object_name' at the top level alongside key:value pairs."""
        self.validate()
        out = {"object_name": self.object_name}
        out.update(copy.deepcopy(self.data))
        return out

    @classmethod
    def from_dict(cls, raw_data: Dict[str, Any]) -> 'Metadata':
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

        self._data: Dict[str, Dict[str, Any]] = {
            obj_type: {} for obj_type in self.VALID_OBJECT_TYPES
        }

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

        with zipfile.ZipFile(self.filepath, 'r') as zf:
            if self.MANIFEST_NAME not in zf.namelist():
                raise LayerfileError(f"Invalid Layerfile: Missing '{self.MANIFEST_NAME}'.")

            try:
                manifest_raw = zf.read(self.MANIFEST_NAME).decode('utf-8')
                manifest = json.loads(manifest_raw)
            except Exception as e:
                raise LayerfileError(f"Corrupted '{self.MANIFEST_NAME}': {e}")

            self.project_name = manifest.get("project_name", "Untitled")
            self.version = manifest.get("version", 2)
            self.timestamp = manifest.get("timestamp", 0)

            if self.version != 2:
                raise LayerfileError(f"Unsupported version: {self.version}")

            objects_registry = manifest.get("objects", {})

            load_order = ["stakes", "layers", "metadata"]
            for obj_type in load_order:
                items = objects_registry.get(obj_type, {})
                for obj_id, internal_path in items.items():
                    try:
                        raw_obj = zf.read(internal_path).decode('utf-8')
                        parsed_json = json.loads(raw_obj)

                        if obj_type == "stakes":
                            Stake.from_dict(parsed_json)
                        elif obj_type == "layers":
                            Layer.from_dict(parsed_json)
                        elif obj_type == "metadata":
                            Metadata.from_dict(parsed_json)

                        self._data[obj_type][obj_id] = parsed_json
                    except KeyError:
                        raise LayerfileError(
                            f"Manifest lists '{internal_path}', but it is missing from the archive."
                        )

    # -------------------------------------------------------------------------
    # Stake Management & Relational Integrity
    # -------------------------------------------------------------------------
    def add_stake(self, stake_id: str, stake: Stake):
        """Validates and adds a Stake object to the Layerfile."""
        if not isinstance(stake, Stake):
            raise TypeError("Expected a 'Stake' instance.")
        self._data["stakes"][stake_id] = stake.to_dict()
        self.timestamp = int(time.time())

    def get_stake(self, stake_id: str) -> Stake:
        """Retrieves a stake by ID and returns it as a validated Stake instance."""
        raw_stake = self.get_object("stakes", stake_id)
        return Stake.from_dict(raw_stake)

    def remove_stake(self, stake_id: str):
        """Removes a stake ONLY if it is not currently associated with any Layer."""
        if stake_id not in self._data["stakes"]:
            raise KeyError(f"No stake found with ID '{stake_id}'.")

        dependent_layers = [
            layer_id for layer_id, layer_data in self._data["layers"].items()
            if layer_data.get("stake_id") == stake_id
        ]
        if dependent_layers:
            raise StakeInUseError(
                f"Cannot delete stake '{stake_id}' because it is currently the point of "
                f"reference for layer(s): {dependent_layers}. Reassign the layer(s) to "
                "a different stake first."
            )

        del self._data["stakes"][stake_id]
        self.timestamp = int(time.time())

    def _resolve_layer_stake(self, stake_id: str) -> str:
        """
        Ensures the stake exists. If the selected stake is a 'reference' stake,
        alerts the user, generates an identical 'hub' stake, and returns the new hub ID.
        """
        if stake_id not in self._data["stakes"]:
            raise LayerValidationError(
                f"Cannot associate layer with stake '{stake_id}': Stake does not exist in Layerfile."
            )

        stake_obj = self.get_stake(stake_id)
        if stake_obj.stake_type == "reference":
            new_hub_id = f"{stake_id}_hub"
            counter = 1
            while new_hub_id in self._data["stakes"]:
                new_hub_id = f"{stake_id}_hub_{counter}"
                counter += 1

            warnings.warn(
                f"Reference stake '{stake_id}' was selected as a layer point of reference. "
                f"Automatically generating an identical hub stake with ID '{new_hub_id}'.",
                LayerfileUserWarning,
                stacklevel=3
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
    def add_layer(self, layer_id: str, layer: Layer):
        """
        Validates and adds a Layer to the Layerfile. Handles automatic reference-to-hub
        stake promotion if necessary.
        """
        if not isinstance(layer, Layer):
            raise TypeError("Expected a 'Layer' instance.")

        resolved_stake_id = self._resolve_layer_stake(layer.stake_id)
        layer.stake_id = resolved_stake_id

        self._data["layers"][layer_id] = layer.to_dict()
        self.timestamp = int(time.time())

    def get_layer(self, layer_id: str) -> Layer:
        """Retrieves a Layer by ID and returns it as a validated Layer instance."""
        raw_layer = self.get_object("layers", layer_id)
        return Layer.from_dict(raw_layer)

    def change_layer_stake(self, layer_id: str, new_stake_id: str, copy_existing: bool = False) -> str:
        """Changes the point of reference for a layer so the old stake can be freed/deleted."""
        layer = self.get_layer(layer_id)

        if copy_existing:
            if new_stake_id in self._data["stakes"]:
                raise ValueError(f"Stake ID '{new_stake_id}' already exists.")
            current_stake = self.get_stake(layer.stake_id)
            stake_copy = copy.deepcopy(current_stake)
            self.add_stake(new_stake_id, stake_copy)
            resolved_id = new_stake_id
        else:
            resolved_id = self._resolve_layer_stake(new_stake_id)

        layer.stake_id = resolved_id
        self._data["layers"][layer_id] = layer.to_dict()
        self.timestamp = int(time.time())
        return resolved_id

    # -------------------------------------------------------------------------
    # Metadata Management (Supports Multiple Metadata Objects)
    # -------------------------------------------------------------------------
    def add_metadata(self, metadata_id: str, metadata: Metadata | Dict[str, Any]):
        """
        Validates and adds a Metadata object (or raw dictionary containing 'object_name')
        to the Layerfile under `metadata/{metadata_id}.json`.
        """
        if isinstance(metadata, dict):
            metadata = Metadata.from_dict(metadata)
        elif not isinstance(metadata, Metadata):
            raise TypeError("Expected a 'Metadata' instance or a dictionary.")

        self._data["metadata"][metadata_id] = metadata.to_dict()
        self.timestamp = int(time.time())

    def get_metadata(self, metadata_id: str) -> Metadata:
        """Retrieves a specific Metadata object by its ID."""
        raw_meta = self.get_object("metadata", metadata_id)
        return Metadata.from_dict(raw_meta)

    def list_metadata_names(self) -> Dict[str, str]:
        """
        Returns a mapping of `{metadata_id: object_name}` for all Metadata objects
        in the Layerfile so multiple metadata files can be easily differentiated.
        """
        return {
            m_id: m_data.get("object_name", m_id)
            for m_id, m_data in self._data["metadata"].items()
        }

    def remove_metadata(self, metadata_id: str):
        """Removes a Metadata object from the Layerfile."""
        if metadata_id not in self._data["metadata"]:
            raise KeyError(f"No metadata found with ID '{metadata_id}'.")
        del self._data["metadata"][metadata_id]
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
        try:
            return self._data[obj_type][obj_id]
        except KeyError:
            raise KeyError(f"No {obj_type} found with ID '{obj_id}'.")

    def remove_object(self, obj_type: str, obj_id: str):
        if obj_type == "stakes":
            self.remove_stake(obj_id)
        elif obj_type == "metadata":
            self.remove_metadata(obj_id)
        elif obj_type in self._data and obj_id in self._data[obj_type]:
            del self._data[obj_type][obj_id]
            self.timestamp = int(time.time())

    def list_objects(self, obj_type: str = None) -> Dict[str, List[str]] | List[str]:
        if obj_type:
            if obj_type not in self.VALID_OBJECT_TYPES:
                raise ValueError(f"Invalid object type: {obj_type}")
            return list(self._data[obj_type].keys())
        return {k: list(v.keys()) for k, v in self._data.items()}

    def save(self):
        """Compiles the in-memory data and writes the .lyr zip file to disk."""
        self.timestamp = int(time.time())

        manifest = {
            "project_name": self.project_name,
            "version": self.version,
            "timestamp": self.timestamp,
            "objects": {obj_type: {} for obj_type in self.VALID_OBJECT_TYPES}
        }

        with zipfile.ZipFile(self.filepath, 'w', compression=zipfile.ZIP_DEFLATED) as zf:
            for obj_type, objects in self._data.items():
                for obj_id, obj_data in objects.items():
                    internal_path = f"{obj_type}/{obj_id}.json"
                    manifest["objects"][obj_type][obj_id] = internal_path

                    json_bytes = json.dumps(obj_data, indent=4).encode('utf-8')
                    zf.writestr(internal_path, json_bytes)

            manifest_bytes = json.dumps(manifest, indent=4).encode('utf-8')
            zf.writestr(self.MANIFEST_NAME, manifest_bytes)

    def __repr__(self):
        counts = {k: len(v) for k, v in self._data.items()}
        return (f"<Layerfile v{self.version} '{self.project_name}' | "
                f"Layers: {counts['layers']}, Stakes: {counts['stakes']}, "
                f"Metadata: {counts['metadata']}>")
