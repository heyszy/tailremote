"""Virtual display phone-aspect /mode smoke check."""

from __future__ import annotations

from typing import Any

from . import CheckResult
from .cdp import CDPClient


def run_virtual_display_smoke(cdp: CDPClient, session_id: str) -> CheckResult:
    """Verify a phone-aspect virtual display /mode request succeeds without dropping the session."""
    res: dict[str, Any] = cdp.evaluate(
        """(async () => {
          const s = window.__smoke;
          const statusResp = await fetch('/api/status', { cache: 'no-store' });
          if (!statusResp.ok) {
            return { ok: false, reason: 'GET /api/status failed: HTTP ' + statusResp.status };
          }
          const status = await statusResp.json();
          const platform = String(status?.platform || '').toLowerCase();
          if (status?.virtualDisplays === false) {
            return { skipped: true, reason: 'virtual displays unsupported on host' };
          }
          if (
            platform === 'windows' &&
            (status?.virtualDisplayDriverInstalled !== true || status?.virtualDisplayDriverDisabled === true)
          ) {
            return { skipped: true, reason: 'Windows virtual display driver unavailable' };
          }

          const displays = Array.isArray(status?.displays) ? status.displays : [];
          const existing = displays.find((d) => d && d.isVirtual);
          let vdispId = existing?.id || null;
          let created = false;
          let origSpec = null;

          if (existing) {
            const ew = Number(existing.width) || 1280;
            const eh = Number(existing.height) || 720;
            const epw = Number(existing.pixelWidth) || ew;
            origSpec = { width: ew, height: eh, hiDPI: epw / Math.max(1, ew) >= 1.5 };
          } else {
            const createResp = await fetch('/api/displays', {
              method: 'POST',
              headers: { 'Content-Type': 'application/json' },
              body: JSON.stringify({ width: 1280, height: 720, hiDPI: platform === 'macos' }),
            });
            if (!createResp.ok) {
              if (createResp.status === 404 || createResp.status === 412) {
                return { skipped: true, reason: 'virtual display unavailable (HTTP ' + createResp.status + ')' };
              }
              return { ok: false, reason: 'POST /api/displays failed: HTTP ' + createResp.status };
            }
            const createdRow = await createResp.json().catch(() => ({}));
            vdispId = createdRow?.id || 'virtual';
            created = true;
          }

          let result = null;
          try {
            const errBefore = (s?.channelErrors || []).length;
            const closeBefore = (s?.channelCloses || []).length;
            const reqBody = platform === 'macos'
              ? { width: 393, height: 852, hiDPI: true }
              : { width: 720, height: 1560, hiDPI: false };

            const modeResp = await fetch('/api/displays/' + encodeURIComponent(vdispId) + '/mode', {
              method: 'POST',
              headers: { 'Content-Type': 'application/json' },
              body: JSON.stringify(reqBody),
            });
            if (!modeResp.ok) {
              const errText = await modeResp.text().catch(() => '');
              result = {
                ok: false,
                reason: 'POST /mode failed: HTTP ' + modeResp.status + (errText ? ' ' + errText.slice(0, 120) : ''),
              };
            } else {
              const row = await modeResp.json().catch(() => ({}));
              const w = Number(row?.width || row?.pixelWidth || 0);
              const h = Number(row?.height || row?.pixelHeight || 0);
              const portraitOk = w > 0 && h > 0 && h > w;
              const floorOk = platform !== 'macos' || (w >= 640 && h >= 600);

              await new Promise((r) => setTimeout(r, 350));
              const connAfter = s?.peer?.connectionState || 'missing';
              const inputAfter = s?.channels?.input?.readyState || 'missing';
              const newErrors = (s?.channelErrors || []).slice(errBefore).length;
              const newCloses = (s?.channelCloses || []).slice(closeBefore).length;
              const sessionAlive =
                connAfter === 'connected' && inputAfter === 'open' && newErrors === 0 && newCloses === 0;

              result = {
                ok: portraitOk && floorOk && sessionAlive,
                platform,
                requested: reqBody.width + 'x' + reqBody.height,
                applied: w + 'x' + h,
                portraitOk,
                floorOk,
                connState: connAfter,
                inputState: inputAfter,
                errors: newErrors,
                closes: newCloses,
              };
            }
          } finally {
            let cleanupError = '';
            try {
              if (created && vdispId) {
                const delResp = await fetch('/api/displays/' + encodeURIComponent(vdispId), { method: 'DELETE' });
                if (!delResp.ok) cleanupError = 'DELETE /api/displays failed: HTTP ' + delResp.status;
              } else if (origSpec && vdispId) {
                const restResp = await fetch('/api/displays/' + encodeURIComponent(vdispId) + '/mode', {
                  method: 'POST',
                  headers: { 'Content-Type': 'application/json' },
                  body: JSON.stringify(origSpec),
                });
                if (!restResp.ok) cleanupError = 'restore POST /mode failed: HTTP ' + restResp.status;
              }
            } catch (err) {
              cleanupError = 'cleanup error: ' + String(err?.message || err);
            }
            if (cleanupError) {
              if (!result) result = { ok: false, reason: cleanupError };
              else {
                result.ok = false;
                result.cleanupError = cleanupError;
              }
            }
          }
          return result || { ok: false, reason: 'unexpected virtual display check termination' };
        })()""",
        session_id,
        timeout=25.0,
    ) or {}

    if res.get("skipped"):
        return CheckResult(
            "6. Virtual /mode",
            True,
            str(res.get("reason") or "skipped"),
            skipped=True,
            status_label="SKIP",
        )

    ok = bool(res.get("ok"))
    if "reason" in res:
        detail = str(res["reason"])
    else:
        detail = (
            f"platform={res.get('platform')}, req={res.get('requested')}, "
            f"applied={res.get('applied')}, conn={res.get('connState')}, "
            f"input={res.get('inputState')}, errors={res.get('errors')}"
        )
    if res.get("cleanupError"):
        detail = f"{detail}; cleanup={res['cleanupError']}"
    return CheckResult("6. Virtual /mode", ok, detail)
