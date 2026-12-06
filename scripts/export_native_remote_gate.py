"""Generate native production transition/guard facts from the TLC export."""
from pathlib import Path
import argparse
import runpy
root = Path(__file__).resolve().parents[1]
t = runpy.run_path(str(root / 'pal_plugin/pal_shell_contracts/_remote_transitions.py'))
lines = ['// Generated from the checked TLC export; do not edit.', '#pragma once',
         '#include <optional>', '#include <string_view>', 'namespace pal::shell::domain::remote {',
         f'inline constexpr std::string_view spec_sha256 = "{t["SPEC_SHA256"]}";']
for enum, values in [('Kind', t['KINDS']), ('Phase', t['PHASES']), ('Event', t['EVENTS'])]:
    lines += [f'enum class {enum} {{ ' + ', '.join(sorted(values)) + ' };',
              f'inline constexpr std::optional<{enum}> parse_{enum.lower()}(std::string_view value) noexcept {{']
    lines += [f'  if(value == "{v}") return {enum}::{v};' for v in sorted(values)]
    lines += ['  return std::nullopt;', '}', f'inline constexpr std::string_view name({enum} value) noexcept {{', '  switch(value) {']
    lines += [f'  case {enum}::{v}: return "{v}";' for v in sorted(values)]
    lines += ['  }', '  return {};', '}']
lines += ['inline constexpr bool valid(Kind kind, Phase phase) noexcept {',
          '  return ' + ' || '.join(f'(kind == Kind::{k} && phase == Phase::{p})' for k,p in sorted(t['VALID_PHASES'])) + ';', '}']
lines += ['inline constexpr Phase advance(Kind kind, bool hold, Phase phase, Event event) noexcept {']
for (k,h,p,e),target in sorted(t['TRANSITIONS'].items()):
    if (k,p) in t['VALID_PHASES']:
        lines += [f'  if(kind == Kind::{k} && hold == {str(h).lower()} && phase == Phase::{p} && event == Event::{e}) return Phase::{target};']
lines += ['  return phase;', '}', 'inline constexpr bool permitted(Kind kind, Phase phase, bool exact, bool session, bool same_epoch) noexcept {']
for k,p,r,same in sorted(t['PERMITTED']):
    relation = 'exact' if r == 'exact' else '(!exact && session)' if r == 'session' else '(!exact && !session)'
    lines += [f'  if(kind == Kind::{k} && phase == Phase::{p} && {relation} && same_epoch == {str(same).lower()}) return true;']
lines += ['  return false;', '}', 'inline constexpr std::string_view public_phase(Phase phase) noexcept {', '  switch(phase) {']
lines += [f'  case Phase::{p}: return "{public}";' for p,public in sorted(t['PUBLIC_PHASE'].items())]
lines += ['  }', '  return {};', '}', 'inline constexpr bool unsigned_phase(Phase phase) noexcept {',
          '  return ' + ' || '.join(f'phase == Phase::{p}' for p in sorted(t['UNSIGNED_PHASES'])) + ';', '}', '}','']
text='\n'.join(lines)
p=root/'native/domain/remote_gate_generated.hpp'
parser=argparse.ArgumentParser(); parser.add_argument('--check',action='store_true'); args=parser.parse_args()
if args.check:
    if p.read_text() != text: raise SystemExit('native remote gate facts drifted from TLC export')
else: p.write_text(text)
