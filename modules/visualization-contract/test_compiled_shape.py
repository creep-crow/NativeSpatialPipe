import copy
import random
import sys
import unittest
from contract import SCHEMA, _compile_shape, _validate_shape_interpreted, validate_shape
from fixtures import examples, object_item, snapshot


def paths(value, prefix=()):
    yield prefix
    if isinstance(value, dict):
        for key, item in value.items():
            yield from paths(item, prefix + (key,))
    elif isinstance(value, list):
        for index, item in enumerate(value):
            yield from paths(item, prefix + (index,))


class CompiledShapeTests(unittest.TestCase):
    def test_acceptance_matches_interpreter_on_fixtures_and_mutations(self):
        fast = _compile_shape(SCHEMA)
        fixtures = list(examples().values())
        rng = random.Random(240)
        cases = list(fixtures)
        replacements = [
            None,
            True,
            False,
            0,
            -1,
            2**54,
            0.5,
            float("nan"),
            float("inf"),
            "",
            [],
            {},
            "unexpected",
        ]
        for _ in range(700):
            value = copy.deepcopy(rng.choice(fixtures))
            path = rng.choice(list(paths(value)))
            replacement = copy.deepcopy(rng.choice(replacements))
            if path:
                target = value
                for key in path[:-1]:
                    target = target[key]
                if isinstance(target, dict) and rng.random() < 0.3:
                    del target[path[-1]]
                else:
                    target[path[-1]] = replacement
            else:
                value = replacement
            cases.append(value)
        for value in cases:
            results = []
            for check in (fast, lambda item: _validate_shape_interpreted(item, SCHEMA)):
                try:
                    check(value)
                    results.append(True)
                except ValueError:
                    results.append(False)
            self.assertEqual(results[0], results[1])

    def test_failure_diagnostics_and_custom_schemas_preserved(self):
        for value in ({}, None, {"forbiddenPCM": [0.0]}):
            with self.assertRaises(ValueError) as original:
                _validate_shape_interpreted(value, SCHEMA, "input")
            with self.assertRaises(ValueError) as fast:
                validate_shape(value, SCHEMA, "input")
            self.assertEqual(str(original.exception), str(fast.exception))
        schema = {"type": "integer", "minimum": 0}
        validate_shape(1, schema)
        schema["minimum"] = 2
        with self.assertRaises(ValueError):
            validate_shape(1, schema)

    def test_valid_128_object_snapshot_raises_zero_value_errors(self):
        fast = _compile_shape(SCHEMA)
        steady = snapshot()
        steady["taps"]["decoded-input"]["objects"] = [
            object_item(slot=i, generation=1, raw=[float(i + 1), 0.5, -1.0])
            for i in range(128)
        ]
        burst = copy.deepcopy(steady)
        burst["events"] = [
            dict(
                eventId=f"0:{i}:1:onset",
                objectKey=dict(
                    sessionId="fixture-session",
                    streamEpoch=0,
                    slot=i,
                    generation=1,
                ),
                kind="onset",
                sourceTimeUs=50000,
                expiresTimeUs=550000,
                spatial=obj["spatial"],
                strength=0.25,
                risePerSecond=None,
                endReason=None,
                exactEosSample=None,
            )
            for i, obj in enumerate(burst["taps"]["decoded-input"]["objects"])
        ]
        cases = [*examples().values(), steady, burst]
        for value in cases:
            caught = 0

            def tracer(frame, event, arg):
                nonlocal caught
                if event == "exception" and issubclass(arg[0], ValueError):
                    caught += 1
                return tracer

            sys.settrace(tracer)
            try:
                fast(value)
            finally:
                sys.settrace(None)
            self.assertEqual(caught, 0)


if __name__ == "__main__":
    unittest.main()
