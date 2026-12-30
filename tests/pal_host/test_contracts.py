import unittest

from pal_shell_native.adapter import Completion
from pal_shell_native.observations import event_metadata, observation_is_current, output_since
from pal_shell_native.tools import session_affordances, SESSION_GUIDANCE, RESIDENT_SESSION_GUIDANCE


class NativeContractTests(unittest.TestCase):
    def test_all_run_contracts_agree_on_optional_stdin_and_pty_conflict(self):
        import jsonschema
        from pydantic import ValidationError
        from pal_shell_native.tools import RunInput
        from pal_shell_native.capabilities import NativeRunInput, TargetRunInput
        for model in (RunInput, NativeRunInput, TargetRunInput):
            for stdin in (None, '', '中文\x00\n$HOME'):
                args = {'cmd': 'cat', 'stdin': stdin}
                self.assertEqual(model.model_validate(args).stdin, stdin)
                jsonschema.validate(args, model.model_json_schema())
            args = {'cmd': 'cat', 'stdin': '', 'tty': True}
            with self.assertRaises(ValidationError):
                model.model_validate(args)
            with self.assertRaises(jsonschema.ValidationError):
                jsonschema.validate(args, model.model_json_schema())

    def test_session_states_do_not_replay_static_controls(self):
        for sid in (7, 8):
            for status in ('running', 'terminating', 'input_accepted', 'exited', 'cancelled', 'timed_out', 'failed', 'released'):
                for watching in (True, False):
                    with self.subTest(sid=sid, status=status, watching=watching):
                        self.assertEqual(session_affordances({
                            'session_id': sid, 'status': status, 'watching': watching,
                            'tty': True, 'has_wake': True, 'remaining_ms': 50,
                        }), [])

    def test_only_clean_exits_omit_shell_metadata(self):
        from pal_shell_native.native_tools import _shell_metadata
        from pal_shell_native.output_contract import ShellCompleteResult, EffectOutcome
        facts = dict(status="exited", returncode=0, signal=0, truncated=False)
        result = ShellCompleteResult(output=facts, effect=EffectOutcome.APPLIED, llm_text="stdout:\nok", shell_metadata=facts)
        self.assertEqual(_shell_metadata(result, True).metadata, {})
        self.assertEqual(result.output, facts)
        for change in (dict(returncode=7), dict(signal=9), dict(truncated=True), dict(status="timed_out"),
                       dict(error="failed"), dict(output_error="lost"), dict(observation_error="offline")):
            with self.subTest(change=change):
                updated = result.model_copy(update={"shell_metadata": facts | change})
                text = _shell_metadata(updated, True).meta
                self.assertIn("[Shell status]", text)
                self.assertIn("Output truncated" if "truncated" in change else str(next(iter(change.values()))), text)
                self.assertNotIn("null", text)

    def test_wait_choices_are_scoped_to_live_waits(self):
        from pal_shell_native.native_tools import _shell_metadata, _wait_guidance
        from pal_shell_native.output_contract import ShellCompleteResult, EffectOutcome
        facts = dict(session_id=7, status='running', remaining_ms=87182, watching=True, tty=False)
        result = ShellCompleteResult(output={}, effect=EffectOutcome.APPLIED, llm_text='', shell_metadata=facts)
        notice = _shell_metadata(result, True)
        self.assertTrue(notice.includes_stop_hint)
        self.assertFalse(_shell_metadata(result, True, stop_hint_sent=True).includes_stop_hint)
        first = notice.meta
        self.assertNotIn('call_tool(', first)
        self.assertIn('delivered automatically', first)
        failed = result.model_copy(update={'shell_metadata': dict(facts, observation_error='offline')})
        failure_hint = _shell_metadata(failed, True).meta
        self.assertNotIn('delivered automatically', failure_hint)
        self.assertIn('notification failed', failure_hint)
        self.assertNotIn('extend_shell_session', first)
        self.assertIn('terminate_shell_session', first)
        self.assertIn('Still waiting', first)
        again = _shell_metadata(result, True, waited=True, stop_hint_sent=True).meta
        self.assertIn('Still waiting', again)
        self.assertNotIn('terminate_shell_session', again)
        waited = _shell_metadata(result, True, waited=True).meta
        self.assertIn('session_id=7', waited)
        self.assertIn('extend_shell_session(extend_by_ms: integer 1..2147483647)', waited)
        self.assertIn('read_shell_session(wait_ms: integer 1..300000)', waited)
        self.assertIn('terminate_shell_session', waited)
        for remaining in (0, None):
            self.assertNotIn('extend_shell_session', _wait_guidance(dict(facts, remaining_ms=remaining)))
        self.assertNotIn('extend_shell_session', _wait_guidance(dict(facts, has_deadline=False)))
        self.assertNotIn('read_shell_session', _wait_guidance(dict(facts, tty=True)))
        for status in ('exited', 'timed_out', 'cancelled', 'terminating', 'failed'):
            self.assertEqual(_wait_guidance(dict(facts, status=status)), '')
        self.assertEqual(_wait_guidance(dict(facts, output_error='unavailable')), '')

    def test_failed_output_has_bound_recovery_even_after_exit(self):
        for sid in (7, 8):
            hints = session_affordances({'session_id': sid, 'status': 'exited', 'output_error': 'disk full'})
            self.assertEqual(len(hints), 1)
            self.assertEqual(hints[0].tool, 'call_tool')
            self.assertEqual(hints[0].arguments, {'name': 'read_shell_session', 'args': {'session_id': sid}})
        hints = session_affordances({'session_id': 0, 'output_error': 'disk full'}, output_ref='saved-call')
        self.assertEqual(hints[0].arguments['args'], {'output_ref': 'saved-call'})
        self.assertEqual(session_affordances({'output_error': 'disk full'}), [])
        self.assertEqual(session_affordances({'status': 'exited'}, output_ref='saved-call'), [])

    def test_guidance_keeps_host_specific_actions_out_of_shared_contract(self):
        self.assertIn(SESSION_GUIDANCE.use_when, RESIDENT_SESSION_GUIDANCE.use_when)
        self.assertIn('watch(wait_ms', SESSION_GUIDANCE.use_when)
        self.assertNotIn('retry_notification', SESSION_GUIDANCE.use_when)

    def test_event_identity_kind_and_obsolete_observations(self):
        result = {'status': 'running', 'event_kind': 'wait_expired', 'runtime_epoch': 'epoch', 'event_sequence': 2, 'watch_generation': 3}
        completion = Completion(7, 'origin', result)
        metadata = event_metadata(completion)
        self.assertEqual(metadata['source'], 'execution.shell.wait_expired')
        self.assertEqual(metadata['event_id'], 'shell:epoch:7:2')
        self.assertTrue(observation_is_current(result, {'watch_generation': 3}))
        for state in ({'watching': False}, {'watch_generation': 4}, {'latest_status': 'exited'}, {'latest_status': 'terminating'}):
            self.assertFalse(observation_is_current(result, state))
        self.assertTrue(observation_is_current({**result, 'status': 'exited'}, {'latest_status': 'terminating'}))
        loaded = {'stdout_bytes': b'oldnew', 'stderr_bytes': b'err', 'stdout': 'oldnew'}
        delta = output_since(loaded, {'stdout': 3})
        self.assertEqual(delta['stdout'], 'new')
        self.assertEqual(loaded['stdout'], 'oldnew')
