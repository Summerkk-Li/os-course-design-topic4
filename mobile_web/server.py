#!/usr/bin/env python3
"""
华为云 IoTDA 应用侧真实 HTTP 查询后端（课题四：工业设备预测性维护边缘节点）
支持两种华为云真实鉴权方式（任选其一，环境变量或前端配置，不写死密钥）：
  1. 华为云 IAM Token（POST https://iam.cn-north-4.myhuaweicloud.com/v3/auth/tokens）
  2. 直接传入 X-Auth-Token
调用真实华为云 IoTDA REST API：
  - GET /v5/iot/{project_id}/devices/{device_id}
  - GET /v5/iot/{project_id}/devices/{device_id}/shadow
"""
import json
import os
import ssl
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

# 课题四华为云 IoTDA 公开接入参数（来自控制台总览，不含任何密钥）
DEFAULT_CONFIG = {
    "region": os.environ.get("IOTDA_REGION", "cn-north-4"),
    "endpoint": os.environ.get(
        "IOTDA_ENDPOINT",
        "https://0f7b790e68.st1.iotda-app.cn-north-4.myhuaweicloud.com",
    ),
    "project_id": os.environ.get("IOTDA_PROJECT_ID", ""),
    "instance_id": os.environ.get("IOTDA_INSTANCE_ID", "e3a04f52-e01e-42e2-b2bf-5691246ed9bc"),
    "device_id": os.environ.get("IOTDA_DEVICE_ID", "6af680797f2e6c302fad01ef_device_001"),
    "iam_domain": os.environ.get("HWC_IAM_DOMAIN", ""),
    "iam_user": os.environ.get("HWC_IAM_USER", ""),
    "iam_password": os.environ.get("HWC_IAM_PASSWORD", ""),
    "x_auth_token": os.environ.get("HWC_X_AUTH_TOKEN", ""),
}

STATE: dict[str, Any] = {
    "config": dict(DEFAULT_CONFIG),
    "token": DEFAULT_CONFIG["x_auth_token"],
    "token_expire_ts": 0.0,
    "history": [],          # 历史特征点（最多保留 120 条）
    "chunk_assembly": {},   # frame_id -> {"total": N, "chunks": {idx: hex_str}}
    "completed_frames": [], # 已完整重组的帧列表
    "chunk_stats": {"seen_frames": 0, "complete_frames": 0, "crc_errors": 0},
}

STATIC_DIR = Path(__file__).parent / "static"


def http_json_request(method: str, url: str, headers: dict[str, str], body: dict | None = None) -> tuple[int, dict, Any]:
    data = json.dumps(body).encode("utf-8") if body is not None else None
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    ctx = ssl.create_default_context()
    try:
        with urllib.request.urlopen(req, timeout=10, context=ctx) as resp:
            raw = resp.read().decode("utf-8", errors="replace")
            resp_headers = {k.lower(): v for k, v in resp.headers.items()}
            return resp.status, resp_headers, json.loads(raw) if raw else {}
    except urllib.error.HTTPError as e:
        raw = e.read().decode("utf-8", errors="replace")
        try:
            payload = json.loads(raw)
        except Exception:
            payload = {"raw_error": raw}
        return e.code, {}, payload


def get_iam_token() -> tuple[str | None, str]:
    cfg = STATE["config"]
    if cfg.get("x_auth_token"):
        return cfg["x_auth_token"], "using manual X-Auth-Token"

    if STATE["token"] and time.time() < STATE["token_expire_ts"]:
        return STATE["token"], "cached IAM token"

    if not (cfg.get("iam_domain") and cfg.get("iam_password")):
        return None, "missing Huawei Cloud account/password or X-Auth-Token"

    # 主账号登录时 IAM 用户名与账号名相同，留空自动复用 iam_domain
    iam_user = cfg.get("iam_user") or cfg["iam_domain"]

    iam_url = f"https://iam.{cfg['region']}.myhuaweicloud.com/v3/auth/tokens"
    payload = {
        "auth": {
            "identity": {
                "methods": ["password"],
                "password": {
                    "user": {
                        "name": iam_user,
                        "password": cfg["iam_password"],
                        "domain": {"name": cfg["iam_domain"]},
                    }
                },
            },
            "scope": {"project": {"name": cfg["region"]}},
        }
    }
    status, headers, body = http_json_request("POST", iam_url, {"Content-Type": "application/json"}, payload)
    if status != 201 or "x-subject-token" not in headers:
        return None, f"IAM auth failed HTTP {status}: {body}"

    STATE["token"] = headers["x-subject-token"]
    STATE["token_expire_ts"] = time.time() + 12 * 3600
    # 自动从 IAM 响应补全 project_id
    proj_id = body.get("token", {}).get("project", {}).get("id", "")
    if proj_id and not cfg.get("project_id"):
        cfg["project_id"] = proj_id
    return STATE["token"], "fresh IAM token"


def decode_chunk_hex(chunk_str: str) -> tuple[list[int], bool]:
    """解析分片格式 'HEXDATA:XOR2'（每样本 4 位十六进制，末位附 1 字节异或校验）"""
    if not chunk_str:
        return [], False
    body = chunk_str
    crc_ok = True
    if ":" in chunk_str:
        body, crc_hex = chunk_str.rsplit(":", 1)
        try:
            expected = int(crc_hex, 16) & 0xFF
            calc = 0
            for i in range(0, len(body), 2):
                calc ^= int(body[i : i + 2], 16)
            crc_ok = (calc == expected)
        except Exception:
            crc_ok = False
    samples = []
    for i in range(0, len(body) - 3, 4):
        try:
            v = int(body[i : i + 4], 16)
            if v >= 0x8000:
                v -= 0x10000
            samples.append(v)
        except Exception:
            break
    return samples, crc_ok


def ingest_shadow_properties(props: dict[str, Any], event_time: str) -> None:
    if not props:
        return
    # 记录特征趋势历史
    if "rms" in props:
        point = {
            "ts": event_time or time.strftime("%H:%M:%S"),
            "frame_id": props.get("wave_frame_id", 0),
            "mean": props.get("mean", 0),
            "rms": props.get("rms", 0),
            "peak_to_peak": props.get("peak_to_peak", 0),
            "dom_freq": props.get("dom_freq", 0),
            "dom_amp": props.get("dom_amp", 0),
            "hf_energy": props.get("hf_energy", 0),
            "alarm": props.get("alarm", 0),
            "sample_rate": props.get("sample_rate", 1000),
        }
        hist = STATE["history"]
        if not hist or hist[-1]["ts"] != point["ts"] or hist[-1]["frame_id"] != point["frame_id"]:
            hist.append(point)
            if len(hist) > 120:
                del hist[:-120]

    # 处理原始波形分片重组
    chunk_data = props.get("wave_chunk_data")
    chunk_total = int(props.get("wave_chunk_total") or 0)
    chunk_idx = int(props.get("wave_chunk_idx") or 0)
    frame_id = int(props.get("wave_frame_id") or 0)
    if chunk_data and chunk_total > 0 and frame_id > 0:
        samples, crc_ok = decode_chunk_hex(str(chunk_data))
        if not crc_ok:
            STATE["chunk_stats"]["crc_errors"] += 1
            return
        asm = STATE["chunk_assembly"]
        if frame_id not in asm:
            asm[frame_id] = {"total": chunk_total, "chunks": {}, "completed": False}
            STATE["chunk_stats"]["seen_frames"] += 1
        entry = asm[frame_id]
        entry["chunks"][chunk_idx] = samples
        if not entry["completed"] and len(entry["chunks"]) == entry["total"]:
            full_wave = []
            for idx in range(entry["total"]):
                full_wave.extend(entry["chunks"].get(idx, []))
            entry["completed"] = True
            STATE["chunk_stats"]["complete_frames"] += 1
            STATE["completed_frames"].append({"frame_id": frame_id, "samples": full_wave, "ts": event_time})
            if len(STATE["completed_frames"]) > 10:
                del STATE["completed_frames"][:-10]


def fetch_iotda_live() -> dict[str, Any]:
    token, auth_note = get_iam_token()
    cfg = STATE["config"]
    if not token:
        return {"ok": False, "error": auth_note, "config_public": public_config()}
    if not cfg.get("project_id"):
        return {"ok": False, "error": "project_id is required (auto-filled when using IAM login)", "config_public": public_config()}

    headers = {
        "X-Auth-Token": token,
        "Instance-Id": cfg["instance_id"],
        "Content-Type": "application/json",
    }
    base = f"{cfg['endpoint'].rstrip('/')}/v5/iot/{cfg['project_id']}/devices/{cfg['device_id']}"
    dev_url = base
    shadow_url = f"{base}/shadow"

    dev_status, _, dev_body = http_json_request("GET", dev_url, headers)
    sh_status, _, sh_body = http_json_request("GET", shadow_url, headers)

    vib_props = {}
    event_time = ""
    if sh_status == 200:
        for svc in sh_body.get("shadow", []):
            if svc.get("service_id") == "VibrationMonitor":
                rep = svc.get("reported", {})
                vib_props = rep.get("properties", {})
                event_time = rep.get("event_time", "")
                ingest_shadow_properties(vib_props, event_time)

    return {
        "ok": (sh_status == 200),
        "auth_note": auth_note,
        "device_api": {"url": dev_url, "http_status": dev_status, "status": dev_body.get("status", "UNKNOWN")},
        "shadow_api": {"url": shadow_url, "http_status": sh_status, "event_time": event_time},
        "properties": vib_props,
        "history": STATE["history"][-40:],
        "chunk_stats": STATE["chunk_stats"],
        "latest_wave": STATE["completed_frames"][-1] if STATE["completed_frames"] else None,
        "raw_shadow": sh_body,
    }


def public_config() -> dict[str, Any]:
    cfg = STATE["config"]
    return {
        "region": cfg["region"],
        "endpoint": cfg["endpoint"],
        "project_id": cfg["project_id"],
        "instance_id": cfg["instance_id"],
        "device_id": cfg["device_id"],
        "has_auth": bool(cfg.get("x_auth_token") or (cfg.get("iam_domain") and cfg.get("iam_password"))),
    }


class Handler(BaseHTTPRequestHandler):
    def _send_json(self, code: int, obj: Any) -> None:
        raw = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def do_GET(self) -> None:
        if self.path == "/" or self.path == "/index.html":
            html = (STATIC_DIR / "index.html").read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(html)))
            self.end_headers()
            self.wfile.write(html)
            return
        if self.path == "/api/config":
            self._send_json(200, public_config())
            return
        if self.path == "/api/live":
            self._send_json(200, fetch_iotda_live())
            return
        self._send_json(404, {"error": "not found"})

    def do_POST(self) -> None:
        length = int(self.headers.get("Content-Length", "0"))
        body = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
        if self.path == "/api/config":
            for k in ("region", "endpoint", "project_id", "instance_id", "device_id",
                      "iam_domain", "iam_user", "iam_password", "x_auth_token"):
                if k in body and body[k] is not None:
                    STATE["config"][k] = str(body[k]).strip()
            STATE["token"] = STATE["config"].get("x_auth_token", "")
            STATE["token_expire_ts"] = 0.0
            self._send_json(200, {"ok": True, "config": public_config()})
            return
        self._send_json(404, {"error": "not found"})

    def log_message(self, fmt: str, *args: Any) -> None:
        pass


def main() -> None:
    port = int(os.environ.get("PORT", "8088"))
    srv = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    print(f"[Topic4 Mobile/Web Client] Listening on http://0.0.0.0:{port}", flush=True)
    print(f"  IoTDA Endpoint : {DEFAULT_CONFIG['endpoint']}", flush=True)
    print(f"  IoTDA DeviceID : {DEFAULT_CONFIG['device_id']}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
