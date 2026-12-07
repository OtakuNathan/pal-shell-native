"""Verify a packaged local engine and the Hub's separately loaded RPC client."""
import os
from pathlib import Path
import subprocess
import sys


def verify(context):
    try:
        from pal.core.runtime import PalCore
        from pal.core.native_host import NativeCoreHost, NativeCoreControlRuntime
        from pal.core.control_runtime import CoreControlRuntime
        from pal.execution.runtime import ExecutionRuntime
        from pal.execution.session_state import FileDeliveryManifest
        from pal.execution.tool_facade import ToolGuidance
        from pal.memory.service import MemoryService
        from pal.shared.diagnostics import diagnostic_text, exception_diagnostic
        from pal.bunshin.verification_builder import SHELL_EVIDENCE_CAPABILITIES

        if not callable(diagnostic_text) or not callable(exception_diagnostic) or not SHELL_EVIDENCE_CAPABILITIES:
            raise RuntimeError("Pal lacks diagnostics or Bunshin shell verification")
        if not all(callable(getattr(host, "active_turn_context", None)) for host in (PalCore, NativeCoreHost)):
            raise RuntimeError("Pal lacks resident active context")
        if not all(callable(getattr(control, member, None))
                   for control in (CoreControlRuntime, NativeCoreControlRuntime)
                   for member in ("can_start_background_turn", "offer_background_observation", "deliver")):
            raise RuntimeError("Pal lacks resident observation or approval admission")
        if "search_enum_fields" not in ToolGuidance.model_fields:
            raise RuntimeError("Pal lacks enum-field tool discovery support")
        if "remote" not in FileDeliveryManifest.__dataclass_fields__ or not callable(ExecutionRuntime.unbind_result_history):
            raise RuntimeError("Pal lacks file delivery or history retirement support")
        if not callable(ExecutionRuntime.prepare_model_context) or not callable(MemoryService.l1_context_view):
            raise RuntimeError("Pal lacks indexed request visibility or observation delivery")
    except (ImportError, AttributeError, RuntimeError) as exc:
        return {"ok": False, "detail": f"Install the matching Pal file-delivery protocol v1 revision: {exc}"}

    root = Path(context["package_dir"]) / "host" if context is not None else Path(__file__).resolve().parent
    if context is not None and not (root / "backend").is_dir():
        return {"ok": False, "detail": "remote package is missing its bundled engine and Hub dependencies"}
    program = """
from pathlib import Path
import os
import sys
from pal_shell_contracts.package_layout import hub_dependency_root
from pal_shell_native.local_engine import LocalEngine
root = Path(sys.argv[1])
engine = LocalEngine(package_root=root)
try:
    dependency = hub_dependency_root(root)
    if dependency is not None:
        sys.path.insert(0, str(dependency))
    import _pal_shell_rpc
    import _pal_shell_host
    import _pal_shell_service
    import _pal_shell_local
    if (getattr(_pal_shell_service, 'SERVICE_VERSION', 0) != 2
            or (dependency is not None and not Path(_pal_shell_service.__file__).resolve().is_relative_to(dependency))):
        raise RuntimeError('matching bundled Portal service required')
    if (getattr(_pal_shell_local, 'LOCAL_HOST_TRANSPORT_VERSION', 0) != 1
            or getattr(_pal_shell_local, 'RETAINED_REPLY_VERSION', 0) != 1
            or (dependency is not None and not Path(_pal_shell_local.__file__).resolve().is_relative_to(dependency))):
        raise RuntimeError('matching bundled local transport required')
    if (getattr(_pal_shell_host, "REMOTE_GATE_VERSION", 0) != 1
            or getattr(_pal_shell_host, "ROUTE_REGISTRY_VERSION", 0) != 3
            or getattr(_pal_shell_host, "SLOT_REQUEST_VERSION", 0) != 1
            or getattr(_pal_shell_host, "SLOT_TRANSPORT_VERSION", 0) != 1
            or getattr(_pal_shell_host, "HOST_FILE_RETENTION_VERSION", 0) != 1
            or getattr(_pal_shell_host, "SNAPSHOT_STREAMER_VERSION", 0) != 1
            or getattr(_pal_shell_host, "HUB_REGISTRY_VERSION", 0) != 1
            or (os.name != "nt" and getattr(_pal_shell_host, "LOCAL_HOST_TRANSPORT_VERSION", 0) != 1)
            or (dependency is not None and not Path(_pal_shell_host.__file__).resolve().is_relative_to(dependency))):
        raise RuntimeError("wrong bundled native host owners")
    gate = _pal_shell_host.RemoteGate(1)
    if gate.status()["has_work"]:
        raise RuntimeError("new gate must have no claims")
    from pal_shell_native.observation_metadata import select_metadata
    semantic_state, snapshot_is_older = select_metadata(resident=True)
    if semantic_state({'status': 'running', 'has_deadline': True, 'remaining_ms': 2, 'elapsed_ms': 3}) != {
            'status': 'running', 'has_deadline': True, 'deadline_elapsed_ms': 5}:
        raise RuntimeError('wrong bundled observation projection')
    if not snapshot_is_older({'status': 'running'}, {'status': 'exited'}):
        raise RuntimeError('wrong bundled observation ordering')
    from pal_shell_worker import PROTOCOL_VERSION
    from pal_shell_worker.files import FILE_PROTOCOL_VERSION
    if (PROTOCOL_VERSION != 4 or FILE_PROTOCOL_VERSION != 1 or not callable(_pal_shell_rpc.channel_request)
            or getattr(_pal_shell_rpc, 'RETAINED_REPLY_VERSION', 0) != 1
            or getattr(_pal_shell_rpc, "CLIENT_REQUEST_VERSION", 0) != 1
            or (dependency is not None and not Path(_pal_shell_rpc.__file__).resolve().is_relative_to(dependency))):
        raise RuntimeError('wrong bundled Hub dependencies')
finally:
    engine.close()
"""
    env = dict(os.environ)
    env["PYTHONPATH"] = str(root) if context is not None else os.pathsep.join(
        filter(None, (str(root), env.get("PYTHONPATH")))
    )
    try:
        result = subprocess.run([sys.executable, "-c", program, str(root)], env=env,
                                capture_output=True, text=True, timeout=20, check=False)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return {"ok": False, "detail": f"Could not check bundled shell dependencies: {exc}"}
    if result.returncode:
        return {"ok": False, "detail": result.stderr[-1600:]}
    return {"ok": True, "local_protocol": 1, "remote_protocol": 4}
