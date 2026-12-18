#!/usr/bin/env python3
"""Auto-detect and package supported TFLite / ESP-DL models for P4_AI_digital."""

import argparse
import hashlib
import importlib.util
import json
import math
import struct
from pathlib import Path


HEADER_SIZE = 64
PARTITION_SIZE = 0x400000
MAGIC = b"P4MOD01\0"
DEFAULT_ESPDL_DIR = Path(__file__).resolve().parents[1] / "managed_components" / "espressif__esp-dl"
GESTURE_LABELS = "one two three four five like ok no_gesture call dislike no_hand".split()


def inspect_gesture_bundle(classifier: Path, detector: Path, espdl_dir=DEFAULT_ESPDL_DIR):
    if inspect_classifier(classifier, espdl_dir) != (11, 128, 128):
        raise ValueError("Gesture classifier must have 11 classes and 128x128 input")
    if inspect_espdet(detector, espdl_dir) != 1:
        raise ValueError("Hand detector must be a one-class ESPDet224 model")
    cls_bytes = classifier.stat().st_size
    offset = (cls_bytes + 15) & ~15
    det_bytes = detector.stat().st_size
    if offset + det_bytes + 8192 > PARTITION_SIZE:
        raise ValueError("Combined gesture models exceed model partition capacity")
    return dict(classifier_model_size=cls_bytes, hand_detector_offset=offset, hand_detector_size=det_bytes)


def inspect_graph(path: Path, espdl_dir: Path = DEFAULT_ESPDL_DIR):
    """Validate graph protocol, not filename, class names or a model whitelist."""
    data = path.read_bytes()
    if len(data) < 24 or data[:4] != b"EDL2":
        raise ValueError("Expected an individual EDL2 model")
    mode, size = struct.unpack_from("<II", data, 4)
    if mode != 0 or size < 8 or size > len(data) - 16:
        raise ValueError("Expected an unencrypted, complete EDL2 payload")
    reader = espdl_dir / "spec/fbs.py"
    if not reader.is_file():
        raise ValueError(
            f"ESP-DL graph reader missing: {reader}. "
            "Run idf.py -B buildidf reconfigure in the project root to download dependencies, "
            "or set --espdl-dir to an ESP-DL component directory containing spec/fbs.py"
        )
    spec = importlib.util.spec_from_file_location("espdl_fbs_reader", reader)
    fbs = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(fbs)
    buf = data[16:16 + size]
    graph_field = fbs._fb_field(buf, fbs._fb_root(buf), fbs._VT_MODEL_GRAPH)
    if not graph_field:
        raise ValueError("Model graph is missing")
    graph = fbs._fb_indirect(buf, graph_field)

    def values(slot):
        field = fbs._fb_field(buf, graph, slot)
        if not field:
            return []
        start, count = fbs._fb_vec(buf, field)
        return [fbs._parse_fb_value_info(buf, fbs._fb_indirect(buf, start + i * 4)) for i in range(count)]

    inputs, outputs = values(fbs._VT_GRAPH_INPUT), values(fbs._VT_GRAPH_OUTPUT)
    return inputs, outputs


def inspect_classifier(path: Path, espdl_dir: Path = DEFAULT_ESPDL_DIR):
    inputs, outputs = inspect_graph(path, espdl_dir)
    if len(inputs) != 1 or len(outputs) != 1:
        raise ValueError("Classification requires one input and one output")
    image, output = inputs[0], outputs[0]
    shape = image["dims"]
    if (len(shape) != 4 or shape[0] != 1 or shape[3] != 3 or
            not all(32 <= n <= 640 for n in shape[1:3]) or image["dtype"] not in (3, 5) or
            len(image["exponents"]) != 1):
        raise ValueError("Expected quantized RGB NHWC [1,H,W,3] input, H/W in [32,640]")
    dims = output["dims"]
    if (len(dims) not in (2, 4) or any(n != 1 for n in dims[:-1]) or
            not 1 <= dims[-1] <= 1024 or output["dtype"] not in (1, 3, 5) or
            (output["dtype"] != 1 and len(output["exponents"]) != 1)):
        raise ValueError("Expected [1,C] or [1,1,1,C] FLOAT/INT8/INT16 output, C in [1,1024]")
    return dims[-1], shape[2], shape[1]


def inspect_espdet_shape(path: Path, espdl_dir: Path = DEFAULT_ESPDL_DIR):
    inputs, outputs = inspect_graph(path, espdl_dir)
    if len(inputs) != 1:
        raise ValueError("ESPDet requires one image input")
    shape = inputs[0]["dims"]
    if (len(shape) != 4 or shape[0] != 1 or shape[3] != 3 or
            any(n < 32 or n > 640 or n % 32 for n in shape[1:3])):
        raise ValueError("Expected NHWC [1,H,W,3], H/W divisible by 32 in [32,640]")
    dtype = inputs[0]["dtype"]
    if dtype not in (3, 5) or len(inputs[0]["exponents"]) != 1:
        raise ValueError("Expected per-tensor INT8 or INT16 input")
    tensors = {v["name"]: v for v in outputs}
    if len(outputs) != 6 or set(tensors) != {f"{kind}{i}" for kind in ("box", "score") for i in range(3)}:
        raise ValueError("ESPDet requires box0..2 and score0..2 graph outputs")
    dims = tensors["score0"]["dims"]
    classes = dims[3] if len(dims) == 4 else 0
    if not 1 <= classes < 64:
        raise ValueError("Expected 1..63 classes")
    for i, stride in enumerate((8, 16, 32)):
        for kind, channels in (("box", 4), ("score", classes)):
            tensor = tensors[f"{kind}{i}"]
            if (tensor["dims"] != [1, shape[1] // stride, shape[2] // stride, channels] or tensor["dtype"] != dtype
                    or len(tensor["exponents"]) != 1):
                raise ValueError(f"Incompatible ESPDet tensor: {kind}{i}")
    return classes, shape[2], shape[1]


def inspect_espdet(path: Path, espdl_dir: Path = DEFAULT_ESPDL_DIR) -> int:
    # Keep legacy packages and the bundled hand detector restricted to 224.
    classes, width, height = inspect_espdet_shape(path, espdl_dir)
    if (width, height) != (224, 224):
        raise ValueError("Legacy ESPDet224 profile requires 224x224 input")
    return classes


def inspect_yolo11_heads(path: Path, espdl_dir: Path = DEFAULT_ESPDL_DIR):
    inputs, outputs = inspect_graph(path, espdl_dir)
    if len(inputs) != 1 or len(outputs) != 6:
        raise ValueError("YOLO11 heads require one input and six outputs")
    image = inputs[0]
    shape = image["dims"]
    if (len(shape) != 4 or shape[0] != 1 or shape[3] != 3 or
            any(n < 32 or n > 640 or n % 32 for n in shape[1:3]) or
            image["dtype"] not in (3, 5) or len(image["exponents"]) != 1):
        raise ValueError("Expected INT8/INT16 NHWC image with H/W divisible by 32, up to 640")
    tensors = {v["name"]: v for v in outputs}
    if set(tensors) != {f"{kind}{i}" for kind in ("box", "score") for i in range(3)}:
        raise ValueError("Expected box0..2 and score0..2 output names")
    dims = tensors["score0"]["dims"]
    classes = dims[3] if len(dims) == 4 else 0
    if not 1 <= classes <= 63:
        raise ValueError("Expected 1..63 classes")
    for i, stride in enumerate((8, 16, 32)):
        for kind, channels in (("box", 64), ("score", classes)):
            tensor = tensors[f"{kind}{i}"]
            if (tensor["dims"] != [1, shape[1] // stride, shape[2] // stride, channels] or
                    tensor["dtype"] != image["dtype"] or len(tensor["exponents"]) != 1):
                raise ValueError(f"Incompatible YOLO11 DFL/logit head: {kind}{i}")
    return classes, shape[2], shape[1]


def detect_backend(model: bytes) -> str:
    if len(model) >= 8 and model[4:8] == b"TFL3":
        return "tflite"
    if len(model) >= 16 and model[:4] == b"EDL2":
        return "espdl"
    raise ValueError("Unknown model format: expected TFLite TFL3 or an individual ESP-DL EDL2 model")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--model", required=True, type=Path)
    parser.add_argument("--backend", choices=("auto", "tflite", "espdl"), default="auto")
    parser.add_argument("--profile", choices=("swift_yolo_v5_decoded_v1", "classifier_v1", "espdl_espdet_224_v1", "espdl_espdet_v1", "espdl_yolo11_heads_v1", "espdl_hand_gesture_v1"))
    parser.add_argument("--hand-detector", type=Path, help="P4 one-class hand ESPDet224 model, required for hand gesture profile")
    parser.add_argument(
        "--espdl-dir", type=Path, default=DEFAULT_ESPDL_DIR,
        help="ESP-DL component directory containing spec/fbs.py "
             "(default: managed_components/espressif__esp-dl under the project root)",
    )
    parser.add_argument("--output", type=Path, default=Path("gesture_model.bin"))
    parser.add_argument("--task", choices=("detection", "classification"), default="detection")
    parser.add_argument("--labels", nargs="+", help="Class names in model output order; required for ESP-DL")
    parser.add_argument("--labels-file", type=Path, help="UTF-8 file, one class name per line in output index order")
    parser.add_argument("--mean", nargs=3, type=float, help="Classification RGB mean in pixel units [0,255]")
    parser.add_argument("--std", nargs=3, type=float, help="Classification RGB std in pixel units, all positive")
    parser.add_argument("--width", type=int, default=192)
    parser.add_argument("--height", type=int, default=192)
    parser.add_argument("--score-threshold", type=float, default=0.50)
    parser.add_argument("--nms-iou", type=float, default=0.60)
    args = parser.parse_args()
    bundle = None
    if args.profile == "espdl_hand_gesture_v1":
        if not args.hand_detector:
            raise SystemExit("Hand gesture profile requires --hand-detector")
        args.task = "classification"
        args.mean = args.mean or [123.675, 116.28, 103.53]
        args.std = args.std or [58.395, 57.12, 57.375]
        if args.labels is None and not args.labels_file:
            args.labels = GESTURE_LABELS.copy()
    elif args.hand_detector:
        raise SystemExit("--hand-detector requires --profile espdl_hand_gesture_v1")
    if args.labels_file:
        if args.labels is not None:
            raise SystemExit("Use --labels or --labels-file, not both")
        args.labels = args.labels_file.read_text(encoding="utf-8-sig").splitlines()

    model = args.model.read_bytes()
    try:
        backend = detect_backend(model)
    except ValueError as exc:
        raise SystemExit(str(exc)) from exc
    if args.backend != "auto" and args.backend != backend:
        raise SystemExit("Requested backend does not match model contents")
    profile = args.profile or ("espdl_espdet_224_v1" if backend == "espdl" else
                               "swift_yolo_v5_decoded_v1" if args.task == "detection" else "classifier_v1")
    if backend == "espdl":
        try:
            if args.task == "classification":
                if profile != "espdl_hand_gesture_v1":
                    raise ValueError("ESP-DL classification requires the bundled espdl_hand_gesture_v1 profile")
                classes, args.width, args.height = inspect_classifier(args.model, args.espdl_dir)
                if (not all(math.isfinite(v) for v in args.mean + args.std) or
                        any(v < 0 or v > 255 for v in args.mean) or min(args.std) <= 0):
                    raise ValueError("Mean must be in [0,255], std must be finite and positive")
            else:
                if profile == "espdl_yolo11_heads_v1":
                    classes, args.width, args.height = inspect_yolo11_heads(args.model, args.espdl_dir)
                elif profile == "espdl_espdet_v1":
                    classes, args.width, args.height = inspect_espdet_shape(args.model, args.espdl_dir)
                elif profile == "espdl_espdet_224_v1":
                    classes = inspect_espdet(args.model, args.espdl_dir)
                    args.width, args.height = 224, 224
                else:
                    raise ValueError("Detection requires an ESPDet or YOLO11 profile")
        except Exception as exc:
            raise SystemExit(f"Unsupported ESP-DL graph: {exc}") from exc
        if args.labels is None or len(args.labels) != classes:
            raise SystemExit(f"Supply --labels with exactly {classes} names in model class order")
        if profile == "espdl_hand_gesture_v1":
            if args.labels != GESTURE_LABELS:
                raise SystemExit("Hand gesture profile requires official 11 labels")
            try:
                bundle = inspect_gesture_bundle(args.model, args.hand_detector, args.espdl_dir)
            except ValueError as exc:
                raise SystemExit(str(exc)) from exc
            model += bytes(bundle["hand_detector_offset"] - len(model)) + args.hand_detector.read_bytes()
    elif profile != ("swift_yolo_v5_decoded_v1" if args.task == "detection" else "classifier_v1"):
        raise SystemExit("TFLite profile does not match task")
    if args.labels is None:
        args.labels = ["Paper", "Rock", "Scissors"]
    if not (32 <= args.width <= 640 and 32 <= args.height <= 640):
        raise SystemExit("Input dimensions must be in [32,640]")
    if not (0 < args.score_threshold < 1 and 0 < args.nms_iou < 1):
        raise SystemExit("Thresholds must be between 0 and 1, exclusive")
    max_labels = 1024 if args.task == "classification" else 63
    if not (1 <= len(args.labels) <= max_labels) or any(not label or '\x00' in label or '\n' in label or '\r' in label for label in args.labels):
        raise SystemExit(f"Expected 1..{max_labels} non-empty, single-line labels without NUL")
    if not model or len(model) > PARTITION_SIZE - HEADER_SIZE - 4096:
        raise SystemExit(f"Model size {len(model)} does not fit the 4 MiB model partition")
    if args.task == "detection" and len(args.labels) < 1:
        raise SystemExit("Detection models require at least one label")

    manifest = {
        "package_version": 1,
        "backend": backend,
        "target": "esp32p4",
        "profile": profile,
        "model_name": args.model.stem,
        "task": args.task,
        "algorithm": profile,
        "input_width": args.width,
        "input_height": args.height,
        "input_layout": "NHWC",
        "input_color": "RGB",
        "input_normalization": "divide_255",
        "resize": "letterbox" if args.task == "detection" else "stretch",
        "pad_value": 114,
        "allow_scale_up": backend == "espdl",
        "score_threshold": args.score_threshold,
        "nms_iou": args.nms_iou,
        "max_detections": 20,
    }
    manifest_data = json.dumps(manifest, separators=(",", ":")).encode("utf-8")
    if backend == "espdl" and args.task == "classification":
        manifest.update(input_normalization="mean_std", input_mean=args.mean, input_std=args.std,
                        output_kind="logits", input_channel_order="RGB")
        if bundle:
            manifest.update(bundle)
        manifest_data = json.dumps(manifest, separators=(",", ":")).encode("utf-8")
    labels_data = ("\n".join(args.labels) + "\n").encode("utf-8")
    # Keep payload 16-byte aligned for ESP-DL's EDL2 reader and optimized kernels.
    # JSON permits trailing whitespace; no header format change is needed.
    manifest_data += b" " * (-(HEADER_SIZE + len(manifest_data) + len(labels_data)) % 16)
    if len(manifest_data) > 4096 or len(labels_data) > 65536:
        raise SystemExit("Manifest exceeds 4096 bytes or labels exceed 65536 bytes")
    digest = hashlib.sha256(model).digest()
    header = struct.pack("<8sIIII32s8s", MAGIC, 1, len(manifest_data), len(labels_data),
                         len(model), digest, bytes(8))
    package = header + manifest_data + labels_data + model
    if len(package) > PARTITION_SIZE:
        raise SystemExit(f"Package size {len(package)} exceeds model partition {PARTITION_SIZE}")

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(package + bytes(PARTITION_SIZE - len(package)))
    print(f"Created {args.output}: model={len(model)} bytes, package={len(package)} bytes, "
          f"partition image={PARTITION_SIZE} bytes")
    print(f"SHA-256: {digest.hex()}")
    print(json.dumps(manifest, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
