import unittest
from tools.testing.train_look_assist_recovery import features, recovery_kelvin, train


class TrainingTest(unittest.TestCase):
    def setUp(self):
        self.db = {"schema": "look-teaching-store.v1", "projects": {}, "clips": {}}
        for name in ["one", "two", "three", "four", "copy"]:
            self.db["projects"][name] = {"ignored": name == "copy"}
            for i in range(20):
                self.db["clips"][name + "__clip" + str(i)] = {
                    "projectId": name, "env": "Indoor",
                    "look": {"Temperature": 6000 - 90*i},
                    "gw_r": 1 + i/100, "gw_b": 1, "wp_r": 1 + i/90, "wp_b": 1,
                    "outputTarget": {"rbRatio": 1.3 + i/50}}

    def test_ignored_flag_requires_a_boolean(self):
        for value in (None, "false", 0, 1, [], {}):
            self.db["projects"]["copy"]["ignored"] = value
            with self.subTest(value=value), self.assertRaises(ValueError):
                train(self.db, [], set())

    def test_duplicate_training_keys_are_rejected_at_every_depth(self):
        from tools.testing.train_look_assist_recovery import load_training_json
        for data in ('{"mirror":"one","mirror":"training"}',
                     '{"projects":{"one":{"ignored":true,"ignored":false}}}',
                     '{"clips":{"one__clip":{"env":"Outdoor","env":"Indoor"}}}'):
            with self.subTest(data=data), self.assertRaises(ValueError):
                load_training_json(data)

    def test_validation_uses_runtime_clamp_and_rounding(self):
        self.assertEqual(recovery_kelvin(5000.5), 5001)
        self.assertEqual(recovery_kelvin(5000.49), 5000)
        for row in self.db["clips"].values():
            row["look"]["Temperature"] = 6500
        _, audit = train(self.db, [], set())
        self.assertEqual(audit["medianMAE"], 500)
        self.assertEqual(audit["ridgeMAE"], 500)
        for row in self.db["clips"].values():
            row["look"]["Temperature"] = 3400
        _, audit = train(self.db, [], set())
        self.assertEqual(audit["medianMAE"], 600)
        self.assertEqual(audit["ridgeMAE"], 600)

    def test_unavailable_folds_keep_original_temperature(self):
        for row in self.db["clips"].values():
            row["look"]["Temperature"] = 2000 if row["projectId"] in ("one", "two") else 7000
        model, audit = train(self.db, [], set())
        self.assertEqual(model["indoorK"], 4500)
        self.assertEqual(audit["medianMAE"], 2500)
        self.assertEqual(audit["ridgeMAE"], 2166.5)
        self.assertEqual(audit["unavailableFolds"], 2)

    def test_reject_model_outside_runtime_limits(self):
        for k in (2200, 8000):
            for row in self.db["clips"].values():
                row["look"]["Temperature"] = k
            with self.subTest(k=k), self.assertRaises(ValueError):
                train(self.db, [], set())

    def test_malformed_target_containers_are_not_missing_targets(self):
        row = self.db["clips"]["one__clip0"]
        for bad in ([], False, 0, "", ["rbRatio"], True):
            row["outputTarget"] = bad
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                train(self.db, [], set())
        row["outputTarget"] = None
        self.assertEqual(train(self.db, [], set())[0]["targets"], 79)

    def test_duplicate_clip_measurements_must_agree(self):
        before = train(self.db, [], set())
        source = self.db["clips"]["one__clip0"]
        self.db["clips"]["one__CLIP0"] = dict(source)
        self.assertEqual(before, train(self.db, [], set()))
        for changed in (dict(look={"Temperature": 2500}), dict(outputTarget={"rbRatio": 7}),
                        dict(env="Outdoor"), dict(gw_b=2)):
            self.db["clips"]["one__clip0"] = dict(source, **changed)
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                train(self.db, [], set())

    def test_conflicting_mirrors_without_original_are_ambiguous(self):
        for name, temp in (("a", 4000), ("b", 6000)):
            self.db["projects"][name] = {}
            self.db["clips"][name + "__clip"] = dict(self.db["clips"]["one__clip0"],
                                                      projectId=name, look={"Temperature": temp})
        with self.assertRaises(ValueError):
            train(self.db, [], set(), {"a": "one", "b": "one"})

    def test_mirrors_cannot_change_fit_or_holdout_weight(self):
        for row in self.db["clips"].values():
            row["look"]["Temperature"] = 6000 if row["projectId"] == "one" else 4000
        original, audit = train(self.db, [], set())
        aliases = {"mirror" + str(i): "one" for i in range(3)}
        for name in aliases:
            self.db["projects"][name] = {}
            for i in range(20):
                clip = "__clip" + str(i)
                self.db["clips"][name + clip.upper()] = dict(self.db["clips"]["one" + clip], projectId=name)
        model, report = train(self.db, [], set(), aliases)
        self.assertEqual(original, model)
        self.assertEqual(audit["validationN"], report["validationN"])

    def test_ineligible_canonical_row_overrules_mirror(self):
        for change in (dict(env="Outdoor"), dict(look={"Temperature": 0}), dict(outputTarget=None)):
            with self.subTest(change=change):
                self.setUp()
                source = self.db["clips"]["one__clip0"]
                mirror = dict(source, projectId="mirror", look={"Temperature": 4000},
                              outputTarget={"rbRatio": 5})
                source.update(change)
                expected, report = train(self.db, [], set())
                self.db["projects"]["mirror"] = {}
                self.db["clips"]["mirror__CLIP0"] = mirror
                model, audit = train(self.db, [], set(), {"mirror": "one"})
                self.assertEqual(expected, model)
                self.assertEqual(report["validationN"], audit["validationN"])

    def test_double_underscore_in_project_does_not_duplicate_clips(self):
        self.db["projects"]["one__camera"] = self.db["projects"].pop("one")
        self.db["projects"]["mirror"] = {}
        for i in range(20):
            key = "__clip" + str(i)
            row = self.db["clips"].pop("one" + key)
            self.db["clips"]["one__camera" + key] = dict(row, projectId="one__camera")
            self.db["clips"]["mirror" + key] = dict(row, projectId="mirror")
        model, audit = train(self.db, [], set(), {"mirror": "one__camera"})
        self.assertEqual(model["targets"], 80)
        self.assertEqual(audit["validationN"], 80)

    def test_chained_alias_cannot_leak_holdout(self):
        model, report = train(self.db, [["mirror", "clip", 2]], {"one"},
                              {"mirror": "mid", "mid": "one"})
        self.assertEqual(model["targets"], 60)
        self.assertNotIn("mid", report["projects"])
        with self.assertRaises(ValueError):
            train(self.db, [], set(), {"one": "mid", "mid": "one"})

    def test_underflow_is_not_a_measurement(self):
        self.assertIsNone(features(dict(gw_r=5e-324, gw_b=7.9, wp_r=1, wp_b=1)))

    def test_delivered_and_alias_containers_are_validated(self):
        for bad in ({"abc": ["one", "clip0", 2.4]}, ["abc"], [["", "a", 1.3]],
                    [[3, "clip0", 1.2]], [["one", "clip0", "bad"]], None):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                train(self.db, bad, set())
        for bad in ([], "abc", {"one": ""}, {3: "one"}, {"one": []}):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                train(self.db, [], set(), bad)
        for rows in ([["mirror", "clip0", 1.8], ["one", "clip0", 1.7]],
                     [["one", "CLIP0", 1.7], ["mirror", "clip0", 1.8]]):
            with self.assertRaises(ValueError):
                train(self.db, rows, set(), {"mirror": "one"})

    def test_boolean_is_not_a_measurement(self):
        model, _ = train(self.db, [["extra", "clip", True]], set())
        self.assertEqual(model["targets"], 80)
        self.assertIsNone(features(dict(gw_r=True, gw_b=1, wp_r=1, wp_b=1)))

    def test_holdout_excludes_entire_project_and_its_export(self):
        model, audit = train(self.db, [["export", "d", 4]], {"four"}, {"export": "four"})
        self.assertEqual(audit["projects"], ["one", "three", "two"])
        self.assertEqual(model["targets"], 60)
        self.assertEqual(audit["validationN"], 60)
        self.assertFalse(model["useRidge"])
        self.assertEqual(audit["medianMAE"], audit["ridgeMAE"])
        self.assertEqual(audit["unavailableFolds"], 3)
        model, audit = train(self.db, [], set())
        self.assertTrue(model["useRidge"])
        self.assertLess(audit["ridgeMAE"], audit["medianMAE"])

    def test_blank_stored_clip_cannot_qualify_a_shoot(self):
        row = self.db["clips"]["three__clip0"]
        for suffix in (" ", "\t", "\n", "\u2003"):
            self.db["clips"] = {k: v for k, v in self.db["clips"].items() if v["projectId"] in ("one", "two")}
            self.db["clips"]["three__" + suffix] = row
            with self.subTest(suffix=suffix), self.assertRaises(ValueError):
                train(self.db, [], set())

    def test_folds_also_need_enough_warmth_targets_to_publish(self):
        for row in self.db["clips"].values():
            if row["projectId"] == "four":
                row["outputTarget"] = None
        _, audit = train(self.db, [], set())
        self.assertEqual(audit["unavailableFolds"], 3)
        for excluded in ("one", "two", "three"):
            with self.assertRaises(ValueError):
                train(self.db, [], {excluded})

    def test_only_measured_shoots_count_for_full_and_held_out_fits(self):
        targets = [["jpg", "a", 2.4]]
        model, audit = train(self.db, targets, {"four"})
        self.assertEqual(audit["unavailableFolds"], 3)
        self.assertFalse(model["useRidge"])
        with self.assertRaises(ValueError):
            train(self.db, targets, {"three", "four"})
        for row in self.db["clips"].values():
            if row["projectId"] == "three":
                row["gw_b"] = 0
        with self.assertRaises(ValueError):
            train(self.db, targets, {"four"})

    def test_delivered_only_projects_train_the_cast_gate_without_fabricating_wb(self):
        model, _ = train(self.db, [], set())
        other, _ = train(self.db, [["jpg", "a", 2.4]] * 10, set())
        self.assertEqual(other["targets"], model["targets"] + 1)
        self.assertEqual(other["slope"], model["slope"])
        self.assertGreater(other["warmLimit"], model["warmLimit"])
        self.assertEqual(other["projects"], 5)

    def test_reject_unusable_samples_and_empty_corpus(self):
        self.assertIsNone(features({"gw_r": 1, "gw_b": 0, "wp_r": 1, "wp_b": 1}))
        self.db["clips"]["one__clip0"]["look"]["Temperature"] = 50000
        self.db["clips"]["one__clip1"]["gw_b"] = 0
        model, _ = train(self.db, [], set())
        self.assertEqual(model["illuminants"], 78)
        self.assertEqual(model["indoor"], 79)
        with self.assertRaises(ValueError):
            train(self.db, [], {"one", "three", "two"})


if __name__ == "__main__":
    unittest.main()
