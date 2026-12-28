"""
dmq_databus.py — Python library for DelegateMQ cross-language interop.

This module provides a high-level Python interface for communicating with C++
DelegateMQ applications. It uses a "Shared Native Core" architecture, wrapping
the native DmqInterop DLL/SO via ctypes.

Key Features:
- Native Performance: Network handling and reliability logic run on native threads.
- Reliable Sends: Each outgoing message is tracked until the peer ACKs it and
  resent on timeout; its outcome is reported through the status callback.
- Thread Safety: Callbacks are invoked on native background threads.
- Consistency: Shares the same wire-protocol and reliability layer as the C++ core.

Requirements:
- DmqInterop.dll (Windows) or libDmqInterop.so (Linux) must be built and accessible.
- pip install msgpack

Architecture Details: docs/INTEROP.md
"""

import ctypes
import os
import sys
import threading
import traceback
from enum import IntEnum

import msgpack


class SendStatus(IntEnum):
    """Outcome of one outgoing message (mirrors DmqSendStatus in DmqInterop.h)."""
    ACKED = 0            # Peer acknowledged the message. Final.
    TIMEOUT = 1          # An attempt timed out; a retry follows unless DELIVERY_FAILED is next.
    DELIVERY_FAILED = 2  # Abandoned: retries exhausted or the send failed immediately. Final.


class ErrorCode(IntEnum):
    """Error categories (mirrors DmqErrorCode in DmqInterop.h)."""
    EXCEPTION = 1         # Native exception; message has details.
    CAP_EXCEEDED = 2      # Too many unacknowledged messages; sends fail until slots free.
    PENDING_EXCEEDED = 3  # Timed-out messages piling up (link down or peer overloaded).
    FAULT = 4             # Library fault; the process aborts after the callback.
    WATCHDOG = 5          # Thread watchdog expired; the process aborts after the callback.
    CALLBACK = 6          # An exception in a user callback (raised by this wrapper).
    TRANSPORT = 7         # A transport couldn't be created (bind/join failed).
    LIBRARY = 8           # A recoverable error the C++ library reported; the message is
                          # "<SOURCE> code=<n> aux=<n> seq=<n> name=<name>" (extras/util/Error.h).
    RECEIVE = 9           # An incoming frame was rejected or the receive failed (rate-limited).


class LogLevel(IntEnum):
    """Severity of a library log line (mirrors DmqLogLevel in DmqInterop.h)."""
    ERR = 1
    WRN = 2
    INF = 3
    DBG = 4


def _to_enum(enum_type, value):
    """The enum member, or the plain int for a value a newer DLL added."""
    try:
        return enum_type(value)
    except ValueError:
        return value


if sys.platform == "win32":
    _FUNCTYPE = ctypes.WINFUNCTYPE
else:
    _FUNCTYPE = ctypes.CFUNCTYPE

# The leading c_void_p is the C API's context pointer. The wrapper passes NULL:
# Python closures already carry their own state.
_MESSAGE_CB = _FUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint16, ctypes.POINTER(ctypes.c_uint8), ctypes.c_uint32)
_STATUS_CB = _FUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint16, ctypes.c_uint16, ctypes.c_int)
_ERROR_CB = _FUNCTYPE(None, ctypes.c_void_p, ctypes.c_int, ctypes.c_uint16, ctypes.c_char_p)
_LOG_CB = _FUNCTYPE(None, ctypes.c_void_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_char_p)


class DmqDataBus:
    """
    Python wrapper for the native DmqInterop DLL.

    Callbacks run on native threads. An exception raised in a message, status or
    log callback is reported to the error callback as ErrorCode.CALLBACK instead
    of being lost. Without an error callback, errors are printed to stderr.

    The native core is one per process: use one DmqDataBus at a time. Callbacks
    are registered with it from start() to stop().

    Usable as a context manager: ``with DmqDataBus(path) as bus: ...`` stops the
    native threads on exit.
    """
    def __init__(self, dll_path=None):
        if dll_path is None:
            # Default to looking in the same directory as the script
            dll_name = "DmqInterop.dll" if sys.platform == "win32" else "libDmqInterop.so"
            dll_path = os.path.join(os.path.dirname(__file__), dll_name)

        if not os.path.exists(dll_path):
            raise FileNotFoundError(f"Could not find native library at {dll_path}")

        self._dll = ctypes.CDLL(dll_path)

        # Define C-API signatures
        self._dll.DmqInterop_SetReliability.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int]
        self._dll.DmqInterop_SetReliability.restype = ctypes.c_int
        self._dll.DmqInterop_SetNodeId.argtypes = [ctypes.c_uint8]
        self._dll.DmqInterop_SetNodeId.restype = ctypes.c_int
        self._dll.DmqInterop_Start.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_int, ctypes.c_char_p]
        self._dll.DmqInterop_Start.restype = ctypes.c_int
        self._dll.DmqInterop_RegisterCallback.argtypes = [ctypes.c_uint16, _MESSAGE_CB, ctypes.c_void_p]
        self._dll.DmqInterop_RegisterCallback.restype = None
        self._dll.DmqInterop_RegisterStatusCallback.argtypes = [_STATUS_CB, ctypes.c_void_p]
        self._dll.DmqInterop_RegisterStatusCallback.restype = None
        self._dll.DmqInterop_RegisterErrorCallback.argtypes = [_ERROR_CB, ctypes.c_void_p]
        self._dll.DmqInterop_RegisterErrorCallback.restype = None
        self._dll.DmqInterop_RegisterLogCallback.argtypes = [_LOG_CB, ctypes.c_void_p]
        self._dll.DmqInterop_RegisterLogCallback.restype = None
        self._dll.DmqInterop_Send.argtypes = [ctypes.c_uint16, ctypes.POINTER(ctypes.c_uint8),
                                              ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint16)]
        self._dll.DmqInterop_Send.restype = ctypes.c_int
        self._dll.DmqInterop_Stop.argtypes = []
        self._dll.DmqInterop_Stop.restype = None

        self._on_error = None
        self._on_status = None
        self._on_log = None
        self._callbacks = {}            # remote ID -> callback(data: bytes)
        self._lock = threading.Lock()
        self._registered = False        # with the DLL, from start() to stop()
        self._in_callback = threading.local()   # .depth > 0 inside a trampoline

        # One native thunk per callback kind, alive as long as this object: the
        # DLL may still be calling a thunk when its callback is replaced, so a
        # thunk is never freed while registered.
        self._native_msg_cb = _MESSAGE_CB(self._message_trampoline)
        self._native_status_cb = _STATUS_CB(self._status_trampoline)
        self._native_error_cb = _ERROR_CB(self._error_trampoline)
        self._native_log_cb = _LOG_CB(self._log_trampoline)

    # ---- Lifecycle -------------------------------------------------------

    def set_reliability(self, enabled=True, timeout_ms=0, max_retries=-1):
        """
        Configure outgoing reliability. Call before start().

        enabled: True (default) tracks ACKs and retries; False sends
                 fire-and-forget with no status callbacks (for peers that don't ACK).
        timeout_ms: time to wait for an ACK per attempt; <= 0 keeps the default (2 s).
        max_retries: resends after the first attempt; < 0 keeps the default (3),
                     0 tracks ACKs without resending.
        """
        if self._dll.DmqInterop_SetReliability(1 if enabled else 0, timeout_ms, max_retries) != 0:
            raise RuntimeError("set_reliability() must be called before start()")

    def set_node_id(self, node_id):
        """
        Set this client's node ID (1-255, 0 = unset), sent in every message header.
        Call before start(). Give each client a unique ID when several send the
        same remote IDs to one peer, so the peer's duplicate filter keeps them apart.
        """
        if not 0 <= node_id <= 255:
            raise ValueError("node_id must be 0-255")
        if self._dll.DmqInterop_SetNodeId(node_id) != 0:
            raise RuntimeError("set_node_id() must be called before start()")

    def start(self, remote_host, recv_port, send_port, multicast_group):
        """
        remote_host: IP of the remote peer (unicast send/command channel).
        recv_port: local port to join for incoming messages.
        send_port: remote port to send messages to (ACKs come back on the same socket).
        multicast_group: multicast group address to join for the incoming channel,
        so multiple clients can receive the same stream concurrently.
        """
        self._register_all()
        res = self._dll.DmqInterop_Start(remote_host.encode('utf-8'), recv_port, send_port,
                                         multicast_group.encode('utf-8'))
        if res != 0:
            self._unregister_all()
            raise RuntimeError(f"DmqInterop_Start failed with error {res} (the error callback has the cause)")

    def stop(self):
        """
        Stop the native threads and close the sockets. Blocks until they exit.
        Each message still awaiting an ACK is reported as SendStatus.DELIVERY_FAILED
        before this returns. Don't call it from a callback (it is ignored there).
        """
        self._dll.DmqInterop_Stop()
        # From a callback the DLL refuses (and reports) the stop: it keeps running,
        # so its callbacks stay registered
        if getattr(self._in_callback, "depth", 0) == 0:
            self._unregister_all()

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        self.stop()
        return False

    # ---- Callbacks -------------------------------------------------------

    def register_callback(self, remote_id, callback):
        """Call callback(data: bytes) for each message received on remote_id."""
        with self._lock:
            self._callbacks[remote_id] = callback
            if self._registered:
                self._dll.DmqInterop_RegisterCallback(remote_id, self._native_msg_cb, None)

    def unregister_callback(self, remote_id):
        """Stop delivering messages for remote_id."""
        with self._lock:
            self._callbacks.pop(remote_id, None)
            if self._registered:
                self._dll.DmqInterop_RegisterCallback(remote_id, _MESSAGE_CB(), None)

    def register_status_callback(self, callback):
        """
        Call callback(remote_id: int, seq: int, status: SendStatus) as each sent
        message is acknowledged, times out, or is abandoned. seq matches the value
        returned by send().
        """
        self._on_status = callback

    def register_error_callback(self, callback):
        """
        Call callback(code: ErrorCode, remote_id: int, message: str) on errors: the
        native core's, the C++ library's (ErrorCode.LIBRARY), rejected incoming
        frames (ErrorCode.RECEIVE) and exceptions in this object's callbacks
        (ErrorCode.CALLBACK).
        """
        self._on_error = callback

    def register_log_callback(self, callback):
        """
        Call callback(level: LogLevel, tag: str, message: str) for each line the C++
        library logs (DMQ_LOG_*). Without one, the lines go to stdout. None goes
        back to stdout.
        """
        with self._lock:
            self._on_log = callback
            if self._registered:
                self._dll.DmqInterop_RegisterLogCallback(
                    self._native_log_cb if callback is not None else _LOG_CB(), None)

    # ---- Sending ---------------------------------------------------------

    def send(self, remote_id, data):
        """
        Send an object or raw bytes to a Remote ID and return its sequence number.
        If data is already 'bytes', it is sent directly. Otherwise, it is
        serialized using MessagePack. The delivery outcome arrives later through
        the status callback, tagged with the returned sequence number.
        """
        if isinstance(data, (bytes, bytearray)):
            payload = bytes(data)
        else:
            payload = msgpack.packb(data, use_bin_type=True)

        buf = (ctypes.c_uint8 * len(payload)).from_buffer_copy(payload)
        seq = ctypes.c_uint16(0)
        res = self._dll.DmqInterop_Send(remote_id, buf, len(payload), ctypes.byref(seq))
        if res != 0:
            raise RuntimeError(f"DmqInterop_Send failed with error {res}")
        return seq.value

    # ---- Internals -------------------------------------------------------

    def _register_all(self):
        """Hand this object's thunks to the DLL (start())."""
        with self._lock:
            self._registered = True
            self._dll.DmqInterop_RegisterErrorCallback(self._native_error_cb, None)
            self._dll.DmqInterop_RegisterStatusCallback(self._native_status_cb, None)
            if self._on_log is not None:
                self._dll.DmqInterop_RegisterLogCallback(self._native_log_cb, None)
            for remote_id in self._callbacks:
                self._dll.DmqInterop_RegisterCallback(remote_id, self._native_msg_cb, None)

    def _unregister_all(self):
        """Take them back (stop()), so the DLL never calls into a collected object."""
        with self._lock:
            if not self._registered:
                return
            self._registered = False
            for remote_id in self._callbacks:
                self._dll.DmqInterop_RegisterCallback(remote_id, _MESSAGE_CB(), None)
            self._dll.DmqInterop_RegisterLogCallback(_LOG_CB(), None)
            self._dll.DmqInterop_RegisterStatusCallback(_STATUS_CB(), None)
            self._dll.DmqInterop_RegisterErrorCallback(_ERROR_CB(), None)

    def _tracked(self, fn, *args):
        """Runs a trampoline, marking this thread as inside a callback."""
        depth = getattr(self._in_callback, "depth", 0)
        self._in_callback.depth = depth + 1
        try:
            fn(*args)
        finally:
            self._in_callback.depth = depth

    def _message_trampoline(self, *args):
        self._tracked(self._message_trampoline_impl, *args)

    def _status_trampoline(self, *args):
        self._tracked(self._status_trampoline_impl, *args)

    def _error_trampoline(self, *args):
        self._tracked(self._error_trampoline_impl, *args)

    def _log_trampoline(self, *args):
        self._tracked(self._log_trampoline_impl, *args)

    def _message_trampoline_impl(self, _context, remote_id, data_ptr, length):
        cb = self._callbacks.get(remote_id)
        if cb is None:
            return
        try:
            cb(ctypes.string_at(data_ptr, length))
        except Exception:
            self._report_error(ErrorCode.CALLBACK, remote_id,
                               f"Exception in callback for remote ID {remote_id}:\n{traceback.format_exc()}")

    def _log_trampoline_impl(self, _context, level, tag, msg):
        cb = self._on_log
        if cb is None:
            return
        try:
            cb(_to_enum(LogLevel, level),
               tag.decode('utf-8', errors='replace') if tag else "",
               msg.decode('utf-8', errors='replace') if msg else "")
        except Exception:
            self._report_error(ErrorCode.CALLBACK, 0, f"Exception in log callback:\n{traceback.format_exc()}")

    def _status_trampoline_impl(self, _context, remote_id, seq, status):
        cb = self._on_status
        if cb is None:
            return
        try:
            cb(remote_id, seq, _to_enum(SendStatus, status))
        except Exception:
            self._report_error(ErrorCode.CALLBACK, remote_id,
                               f"Exception in status callback:\n{traceback.format_exc()}")

    def _error_trampoline_impl(self, _context, code, remote_id, msg):
        self._report_error(_to_enum(ErrorCode, code), remote_id,
                           msg.decode('utf-8', errors='replace') if msg else "")

    def _report_error(self, code, remote_id, message):
        cb = self._on_error
        if cb is not None:
            try:
                cb(code, remote_id, message)
                return
            except Exception:
                message += f"\n(error callback raised:\n{traceback.format_exc()})"
        name = code.name if isinstance(code, ErrorCode) else str(code)
        print(f"DmqDataBus error {name} (remote ID {remote_id}): {message}", file=sys.stderr)
