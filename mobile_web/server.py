#!/usr/bin/env python3
"""
华为云 IoTDA 应用侧真实 HTTP 查询后端（课题四：工业设备预测性维护边缘节点）
支持三种真实华为云鉴权方式，并自动持久化到本地 iotda_credentials.json（已被 .gitignore 忽略）：
  1. 华为云 AK/SK（SDK-HMAC-SHA256 签名，推荐：永久有效、不受 MFA 影响）
  2. 华为云主账号/IAM 账号密码（自动获取并刷新 X-Subject-Token + 自动解析 Project ID）
  3. 手动粘贴 X-Auth-Token
配置一次后自动记住，后续打开网页免输账号直接展示实时数据与分片波形。
"""
from __future__ import annotations

import hashlib
import hmac
import json
import os
import ssl
import time
import urllib.error
import urllib.parse
import urllib.request
from datetime import datetime, timezone
from email.utils import parsedate_to_datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

BASE_DIR = Path(__file__).parent
STATIC_DIR = BASE_DIR / "static"
CRED_FILE = BASE_DIR / "iotda_credentials.json"

DEFAULT_CONFIG = {
    "region": os.environ.get("IOTDA_REGION", "cn-north-4"),
    "endpoint": os.environ.get(
        "IOTDA_ENDPOINT",
        "https://0f7b790e68.st1.iotda-app.cn-north-4.myhuaweicloud.com",
    ),
    "project_id": os.environ.get("IOTDA_PROJECT_ID", ""),
    "instance_id": os.environ.get("IOTDA_INSTANCE_ID", "e3a04f52-e01e-42e2-b2bf-5691246ed9bc"),
    "device_id": os.environ.get("IOTDA_DEVICE_ID", "6af680797f2e6c302fad01ef_device_001"),
    "ak": os.environ.get("HWC_AK", ""),
    "sk": os.environ.get("HWC_SK", ""),
    "iam_domain": os.environ.get("HWC_IAM_DOMAIN", ""),
    "iam_user": os.environ.get("HWC_IAM_USER", ""),
    "iam_password": os.environ.get("HWC_IAM_PASSWORD", ""),
    "x_auth_token": os.environ.get("HWC_X_AUTH_TOKEN", ""),
}


def load_saved_config() -> dict[str, str]:
    cfg = dict(DEFAULT_CONFIG)
    if CRED_FILE.exists():
        try:
            saved = json.loads(CRED_FILE.read_text(encoding="utf-8"))
            for k, v in saved.items():
                if k in cfg and isinstance(v, str) and v.strip():
                    cfg[k] = v.strip()
        except Exception:
            pass
    return cfg


def save_config_to_disk(cfg: dict[str, str]) -> None:
    CRED_FILE.write_text(json.dumps(cfg, ensure_ascii=False, indent=2), encoding="utf-8")
    try:
        os.chmod(CRED_FILE, 0o600)
    except OSError:
        pass


STATE: dict[str, Any] = {
    "config": load_saved_config(),
    "token": "",
    "token_expire_ts": 0.0,
    "history": [],
    "chunk_assembly": {},
    "completed_frames": [],
    "chunk_stats": {"seen_frames": 0, "complete_frames": 0, "crc_errors": 0},
}


def http_json_request(method: str, url: str, headers: dict[str, str], body: dict | None = None) -> tuple[int, dict, Any]:
    data = json.dumps(body).encode("utf-8") if body is not None else None
    ctx = ssl.create_default_context()
    last_err = ""
    for attempt in range(2):
        req = urllib.request.Request(url, data=data, headers=headers, method=method)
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
        except Exception as e:
            last_err = str(e)
            if attempt == 0:
                time.sleep(0.3)
    return 0, {}, {"network_error": last_err}


_CLOCK_OFFSET: float | None = None


def _utc_now() -> datetime:
    """Use Huawei Cloud HTTP Date header when local VM clock is skewed (signing needs accurate time)."""
    global _CLOCK_OFFSET
    if _CLOCK_OFFSET is None:
        _CLOCK_OFFSET = 0.0
        try:
            req = urllib.request.Request("https://iam.cn-north-4.myhuaweicloud.com", method="HEAD")
            try:
                with urllib.request.urlopen(req, timeout=5, context=ssl.create_default_context()) as resp:
                    date_hdr = resp.headers.get("Date")
            except urllib.error.HTTPError as e:
                date_hdr = e.headers.get("Date")
            if date_hdr:
                srv = parsedate_to_datetime(date_hdr)
                if srv.tzinfo is None:
                    srv = srv.replace(tzinfo=timezone.utc)
                _CLOCK_OFFSET = srv.timestamp() - time.time()
        except Exception:
            pass
    return datetime.fromtimestamp(time.time() + _CLOCK_OFFSET, tz=timezone.utc)


def sign_hwc_aksk(method: str, url: str, headers: dict[str, str], ak: str, sk: str,
                  region: str = "cn-north-4", service: str = "iotda", body: bytes = b"") -> dict[str, str]:
    """华为云 IoTDA 标准版官方 V11-HMAC-SHA256 派生密钥签名（HKDF-SHA256）"""
    parsed = urllib.parse.urlparse(url)
    host = parsed.netloc
    uri = parsed.path or "/"
    if not uri.endswith("/"):
        uri += "/"
    query = parsed.query

    sdk_date = _utc_now().strftime("%Y%m%dT%H%M%SZ")
    scope = f"{sdk_date[:8]}/{region}/{service}"

    out_headers = dict(headers)
    out_headers["Host"] = host
    out_headers["X-Sdk-Date"] = sdk_date

    lower_map = {k.lower(): v.strip() for k, v in out_headers.items()}
    signed_keys = sorted(lower_map.keys())
    canonical_headers = "".join(f"{k}:{lower_map[k]}\n" for k in signed_keys)
    signed_headers = ";".join(signed_keys)
    payload_hash = hashlib.sha256(body).hexdigest()

    canonical_req = f"{method.upper()}\n{uri}\n{query}\n{canonical_headers}\n{signed_headers}\n{payload_hash}"
    req_hash = hashlib.sha256(canonical_req.encode("utf-8")).hexdigest()
    string_to_sign = f"V11-HMAC-SHA256\n{sdk_date}\n{scope}\n{req_hash}"

    prk = hmac.new(ak.encode("utf-8"), sk.encode("utf-8"), hashlib.sha256).digest()
    derived_sk = hmac.new(prk, scope.encode("utf-8") + b"\x01", hashlib.sha256).hexdigest()
    signature = hmac.new(derived_sk.encode("utf-8"), string_to_sign.encode("utf-8"), hashlib.sha256).hexdigest()

    out_headers["Authorization"] = (
        f"V11-HMAC-SHA256 Credential={ak}/{scope}, SignedHeaders={signed_headers}, Signature={signature}"
    )
    return out_headers


def get_iam_token() -> tuple[str | None, str]:
    cfg = STATE["config"]
    if cfg.get("x_auth_token"):
        return cfg["x_auth_token"], "X-Auth-Token"

    if STATE["token"] and time.time() < STATE["token_expire_ts"]:
        return STATE["token"], "IAM Token (cached)"

    if not (cfg.get("iam_domain") and cfg.get("iam_password")):
        return None, "尚未配置华为云凭据，请点击下方「云端凭据设置」保存一次（之后永久自动登录）"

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
        return None, f"IAM 登录失败 HTTP {status}: {body}"

    STATE["token"] = headers["x-subject-token"]
    STATE["token_expire_ts"] = time.time() + 12 * 3600
    proj_id = body.get("token", {}).get("project", {}).get("id", "")
    if proj_id and not cfg.get("project_id"):
        cfg["project_id"] = proj_id
        save_config_to_disk(cfg)
    return STATE["token"], "IAM Token (auto)"


def build_auth_headers(method: str, url: str) -> tuple[dict[str, str] | None, str]:
    cfg = STATE["config"]
    base_headers = {
        "Instance-Id": cfg["instance_id"],
    }
    if cfg.get("ak") and cfg.get("sk"):
        return sign_hwc_aksk(method, url, base_headers, cfg["ak"], cfg["sk"], cfg["region"], "iotda"), "AK/SK V11-HMAC-SHA256"

    token, note = get_iam_token()
    if not token:
        return None, note
    base_headers["X-Auth-Token"] = token
    return base_headers, note


def decode_chunk_hex(chunk_str: str) -> tuple[list[int], bool]:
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
            # 仅在收到 0 号分片时新建帧，避免 2s 特征上报里残留的旧 chunk_idx=7 被误记为“新帧”
            if chunk_idx != 0:
                return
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
    cfg = STATE["config"]
    # 若使用账号密码且尚无 project_id，先触发一次 IAM 鉴权以自动补全 project_id
    if not cfg.get("project_id") and not (cfg.get("ak") and cfg.get("sk")):
        tok, note = get_iam_token()
        if not tok:
            return {"ok": False, "error": note, "config_public": public_config()}

    if not cfg.get("project_id"):
        return {"ok": False, "error": "使用 AK/SK 时需填写 Project ID（在华为云「我的凭证 → 项目列表 → cn-north-4」查看）", "config_public": public_config()}

    base = f"{cfg['endpoint'].rstrip('/')}/v5/iot/{cfg['project_id']}/devices/{cfg['device_id']}"
    dev_url = base
    shadow_url = f"{base}/shadow"

    dev_headers, auth_note = build_auth_headers("GET", dev_url)
    if not dev_headers:
        return {"ok": False, "error": auth_note, "config_public": public_config()}
    sh_headers, _ = build_auth_headers("GET", shadow_url)

    now_ts = time.time()
    if STATE.get("dev_cache_body") is not None and now_ts - float(STATE.get("dev_cache_ts", 0)) < 30.0:
        dev_status, dev_body = STATE["dev_cache_status"], STATE["dev_cache_body"]
    else:
        dev_status, _, dev_body = http_json_request("GET", dev_url, dev_headers)
        STATE["dev_cache_ts"] = now_ts
        STATE["dev_cache_status"] = dev_status
        STATE["dev_cache_body"] = dev_body if isinstance(dev_body, dict) else {}
    sh_status, _, sh_body = http_json_request("GET", shadow_url, sh_headers or dev_headers)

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
        "error": "" if sh_status == 200 else f"IoTDA 返回 HTTP {sh_status}: {sh_body}",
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
    has_auth = bool(
        (cfg.get("ak") and cfg.get("sk"))
        or cfg.get("x_auth_token")
        or (cfg.get("iam_domain") and cfg.get("iam_password"))
    )
    return {
        "region": cfg["region"],
        "endpoint": cfg["endpoint"],
        "project_id": cfg["project_id"],
        "instance_id": cfg["instance_id"],
        "device_id": cfg["device_id"],
        "has_auth": has_auth,
        "auth_mode": "AK/SK" if (cfg.get("ak") and cfg.get("sk")) else ("Token" if cfg.get("x_auth_token") else ("Account" if has_auth else "None")),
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
                      "ak", "sk", "iam_domain", "iam_user", "iam_password", "x_auth_token"):
                if k in body and body[k] is not None:
                    val = str(body[k]).strip()
                    if val or k in ("ak", "sk", "iam_user", "x_auth_token"):
                        STATE["config"][k] = val
            STATE["token"] = ""
            STATE["token_expire_ts"] = 0.0
            save_config_to_disk(STATE["config"])
            self._send_json(200, {"ok": True, "config": public_config()})
            return
        self._send_json(404, {"error": "not found"})

    def log_message(self, fmt: str, *args: Any) -> None:
        pass


def main() -> None:
    port = int(os.environ.get("PORT", "8088"))
    srv = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    cfg = public_config()
    print(f"[Topic4 Mobile/Web Client] Listening on http://0.0.0.0:{port}", flush=True)
    print(f"  IoTDA Endpoint : {cfg['endpoint']}", flush=True)
    print(f"  IoTDA DeviceID : {cfg['device_id']}", flush=True)
    print(f"  Saved AuthMode : {cfg['auth_mode']} ({CRED_FILE.name})", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
