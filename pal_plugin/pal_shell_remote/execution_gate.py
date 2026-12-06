"""Wire adapter over the native remote operation/evidence owner."""
from pal_shell_worker.protocol import RemoteError


class ExecutionGate:
    def __init__(self, target):
        import _pal_shell_runtime as native
        if getattr(native, "REMOTE_GATE_VERSION", 0) != 1:
            raise RemoteError("native_incompatible", "Hub requires the matching native remote gate")
        self.target = target
        self._native = native.RemoteGate(target)

    @property
    def operations(self):
        return self._native.view()['operations']

    @property
    def retired(self):
        return self._native.view()['retired']

    @property
    def current_epoch(self):
        return self._native.view()['epoch']

    def _apply(self, action, **request):
        error, created = self._native.apply(action, request)
        if error:
            code, message = {
                1: ('operation_retired', 'Operation is already settled; never resubmit its ID'),
                2: ('runtime_changed', 'Operation belongs to another Runtime'),
                3: ('operation_conflict', 'Operation ID belongs to another request kind or session'),
                4: ('invalid_operation', 'No owned privilege preparation for this operation'),
                5: ('approval_required', 'Privilege preparation has not been confirmed'),
            }[error]
            if error in (1, 2, 3):
                raise RemoteError(code, message, effect='unknown', **(
                    {'operation_id': request['operation_id']} if error == 1 else {}))
            raise RemoteError(code, message)
        return created

    def connected(self, epoch):
        self._apply('connected', epoch=epoch)

    def restore(self, records):
        for record in records:
            self._apply('restore', **record)

    def claim(self, operation_id, epoch, hold_output=False, *, kind='execution'):
        return self._apply('claim', operation_id=operation_id, epoch=epoch, hold_output=hold_output, kind=kind)

    def claim_control(self, operation_id, epoch, session_id):
        return self._apply('claim', operation_id=operation_id, epoch=epoch, session_id=session_id,
                           kind='control', claim_control=True)

    def bind(self, operation_id, epoch):
        self._apply('bind', operation_id=operation_id, epoch=epoch)

    def sign(self, operation_id, epoch):
        return self._apply('sign', operation_id=operation_id, epoch=epoch)

    def failed(self, operation_id, effect, epoch=None):
        self._apply('failed', operation_id=operation_id, effect=effect, epoch=epoch)

    def cancel_prepared(self, operation_id):
        self._apply('cancel', operation_id=operation_id)

    def query_failed(self, operation_id, epoch):
        self._apply('query_failed', operation_id=operation_id, epoch=epoch)

    def reconcile_prepared(self, operation_id, epoch):
        self._apply('reconcile', operation_id=operation_id, epoch=epoch)

    def result(self, operation_id, response, epoch):
        self._apply('result', operation_id=operation_id, response=response, epoch=epoch)

    def snapshot(self, result, epoch, operation_id=None):
        self._apply('snapshot', snapshot=result, epoch=epoch, snapshot_operation=operation_id)

    def release(self, output_id, epoch):
        self._apply('release', output_id=output_id, epoch=epoch)

    def busy(self, epoch, session_id):
        return self._native.busy(epoch or '', epoch is not None, session_id)

    def status(self):
        return self._native.status()
