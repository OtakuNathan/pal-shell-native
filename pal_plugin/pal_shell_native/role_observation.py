"""Local-only role projection: the sandbox has no native Python extensions."""
TERMINAL = frozenset({'exited', 'cancelled', 'timed_out', 'failed'})


def semantic_state(raw):
    keys = ('session_id', 'target', 'status', 'returncode', 'signal',
            'error', 'watching', 'has_deadline', 'has_wake', 'truncated', 'observation_error')
    result = {key: raw[key] for key in keys if key in raw}
    if raw.get('has_deadline') and raw.get('status') not in TERMINAL:
        if raw.get('remaining_ms', 0) > 0:
            result['deadline_elapsed_ms'] = raw.get('elapsed_ms', 0) + raw['remaining_ms']
        else:
            result['deadline_expired'] = True
    if raw.get('has_wake'):
        if raw.get('wake_remaining_ms', 0) > 0:
            result['wake_elapsed_ms'] = raw.get('elapsed_ms', 0) + raw['wake_remaining_ms']
        else:
            result['wake_due'] = True
    return result
