import unittest
from train_look_assist_recovery import features, train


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

    def test_holdout_excludes_entire_project_and_its_export(self):
        model, audit = train(self.db, [["export", "d", 4]], {"four"}, {"export": "four"})
        self.assertEqual(audit["projects"], ["one", "three", "two"])
        self.assertEqual(model["targets"], 60)
        self.assertEqual(audit["validationN"], 60)
        self.assertTrue(model["useRidge"])
        self.assertLess(audit["ridgeMAE"], audit["medianMAE"])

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
