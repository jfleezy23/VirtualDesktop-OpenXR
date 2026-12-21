"""NR model weights belong to the selected executable and apply at launch."""
from unittest import mock

from test_depth_controls import DepthFixture
from test_fg_controls import gui


WEIGHTS = "DLSSNR_Weights"
CHOICES = (("Stock B", 0), ("StrongB NBA", 1), ("StrongB FF7R", 2),
           ("FP8 Two-pass-in-one", 3))


class NrWeightsTests(DepthFixture):
    executable = r"C:\ProfileFixtures\One\fixture.exe"
    other = r"C:\ProfileFixtures\Two\fixture.exe"

    def setUp(self):
        super().setUp()
        features = mock.patch.object(gui.runtime_selection, "host_features", return_value={"nr_weights"})
        features.start()
        self.addCleanup(features.stop)

    def test_host_swap_during_weight_edit_blocks_write(self):
        app = self.app()
        app.load_scope(self.executable)
        app.nr_weights_selector.set("StrongB NBA")
        app.nr_weights_selector.event_generate("<<ComboboxSelected>>")
        with mock.patch.object(gui.runtime_selection, "host_features", return_value={"auto_fg"}):
            self.assertFalse(app.save_profile())
            self.assertTrue(app.profile_dirty)
            self.assertFalse(self.registry.writes)

    def test_each_weight_is_a_game_draft_until_save(self):
        app = self.app()
        store = app.profile_store
        self.registry.values[WEIGHTS] = (2, self.registry.REG_DWORD)
        globals_before = self.registry.values.copy()
        self.assertEqual(store.load(self.executable)[0].get(WEIGHTS), 0)
        with self.assertRaisesRegex(ValueError, "game profile"):
            store.save(None, {WEIGHTS: 1})
        self.assertEqual(str(app.nr_weights_selector.cget("state")), "disabled")
        app.load_scope(self.executable)
        self.assertEqual(str(app.nr_weights_selector.cget("state")), "readonly")
        self.assertEqual(tuple(app.nr_weights_selector.cget("values")), tuple(label for label, _ in CHOICES))
        for label, value in (*CHOICES[1:], CHOICES[0]):
            with self.subTest(weight=label):
                before = store.load(self.executable)[0][WEIGHTS]
                app.nr_weights_selector.set(label)
                app.nr_weights_selector.event_generate("<<ComboboxSelected>>")
                self.assertTrue(app.profile_dirty)
                self.assertEqual(store.load(self.executable)[0][WEIGHTS], before)
                self.assertTrue(app.save_profile())
                self.assertIn("restart", app.status.get().lower())
                self.assertEqual(store._read(store.path(self.executable), WEIGHTS), (value, self.registry.REG_DWORD))
                self.assertEqual(self.registry.values, globals_before)
                self.assertEqual(store.load(self.other)[0][WEIGHTS], 0)
                self.assertEqual(app.nr_weights.get(), label)

    def test_stock_runtime_disables_saved_weight_selector(self):
        app = self.app()
        store = app.profile_store
        store.save(self.executable, {WEIGHTS: 3})
        app.load_scope(self.executable)
        app.saved_runtime_selection = "Stock VDXR"
        app.update_runtime_controls()
        self.assertEqual(str(app.nr_weights_selector.cget("state")), "disabled")
        self.assertEqual(app.nr_weights.get(), "FP8 Two-pass-in-one")
        self.assertFalse(app.save_profile())
        self.assertEqual(store.load(self.executable)[0][WEIGHTS], 3)

    def test_unrelated_saves_keep_an_unset_weight_absent_and_keep_a_saved_weight(self):
        app = self.app()
        store = app.profile_store
        app.load_scope(self.executable)
        app.variables[1].set(82)
        self.assertTrue(app.save_profile())
        self.assertIsNone(store._read(store.path(self.executable), WEIGHTS))
        store.save(self.executable, {WEIGHTS: 3})
        app.load_scope(self.executable)
        app.variables[1].set(83)
        self.assertTrue(app.save_profile())
        self.assertEqual(store.load(self.executable)[0][WEIGHTS], 3)
        self.assertEqual(store.load(self.executable)[0]["DLSSNR_Intensity"], 83)

    def test_stock_can_be_explicitly_selected_on_an_unset_profile(self):
        app = self.app()
        store = app.profile_store
        app.load_scope(self.executable)
        self.assertEqual(app.nr_weights.get(), "Stock B")
        app.nr_weights_selector.event_generate("<<ComboboxSelected>>")
        self.assertTrue(app.save_profile())
        self.assertEqual(store._read(store.path(self.executable), WEIGHTS), (0, self.registry.REG_DWORD))

    def test_weight_only_save_leaves_other_values_inherited(self):
        app = self.app()
        store = app.profile_store
        store.save(None, {"DLSSNR_Enabled": 0, "FrameGenerationMode": 4})
        app.load_scope(self.executable)
        app.nr_weights_selector.set("StrongB NBA")
        app.nr_weights_selector.event_generate("<<ComboboxSelected>>")
        self.assertTrue(app.save_profile())
        store.save(None, {"DLSSNR_Enabled": 1, "FrameGenerationMode": 2})
        values, sources = store.load(self.executable)
        self.assertEqual((values["DLSSNR_Enabled"], values["FrameGenerationMode"]), (1, 2))
        self.assertEqual(sources["DLSSNR_Enabled"], "global")
        self.assertEqual(sources["FrameGenerationMode"], "global")
        self.assertEqual((values[WEIGHTS], sources[WEIGHTS]), (1, "profile"))

    def test_bad_saved_weight_displays_default_preserving_other_choices_and_can_reset(self):
        app = self.app()
        store = app.profile_store
        store.save(self.executable, {"FrameGenerationMode": 3, "DLSSNR_Intensity": 87})
        path = store.path(self.executable)
        for malformed in ((4, self.registry.REG_DWORD), ("3", self.registry.REG_SZ)):
            with self.subTest(malformed=malformed):
                self.registry.keys[path][WEIGHTS] = malformed
                values, sources = store.load(self.executable)
                self.assertEqual((values[WEIGHTS], sources[WEIGHTS]), (0, "invalid"))
                self.assertEqual(values["FrameGenerationMode"], 3)
                self.assertEqual(values["DLSSNR_Intensity"], 87)
                app.load_scope(self.executable)
                self.assertTrue(app.profile_valid)
                self.assertEqual(app.nr_weights.get(), "Stock B")
                self.assertIn(WEIGHTS, app.status.get())
                self.assertEqual(store._read(path, WEIGHTS), malformed)
        app.reset_defaults()
        self.assertEqual(store.load(self.executable)[1][WEIGHTS], "default")
        self.assertEqual(app.nr_weights.get(), "Stock B")


    def test_bad_required_fg_keeps_weights_editable_and_comparisons_isolated(self):
        app = self.app()
        store = app.profile_store
        store.save(self.executable, {WEIGHTS: 3, "DLSSNR_Enabled": 1})
        invalid = (1, self.registry.REG_DWORD)
        self.registry.values["FrameGenerationMode"] = invalid
        before = self.registry.values.copy()
        app.load_scope(self.executable)
        self.assertTrue(app.profile_valid)
        self.assertTrue(app.enabled.get())
        self.assertEqual(app.nr_weights.get(), "FP8 Two-pass-in-one")
        self.assertEqual(app.frame_generation.get(), "Off")
        self.assertEqual(str(app.fg_selector.cget("state")), "disabled")
        self.assertEqual(str(app.nr_weights_selector.cget("state")), "readonly")
        self.assertIn("global", app.status.get().lower())
        self.assertIn("FrameGenerationMode", app.status.get())
        self.assertFalse(app.save_profile())
        app.nr_weights_selector.set("StrongB NBA")
        app.nr_weights_selector.event_generate("<<ComboboxSelected>>")
        self.assertTrue(app.save_profile())
        self.assertEqual(self.registry.values, before)
        path = store.path(self.executable)
        self.assertIsNone(store._read(path, "FrameGenerationMode"))
        self.assertEqual(store._read(path, WEIGHTS), (1, self.registry.REG_DWORD))
        self.assertEqual(store._read(path, "DLSSNR_Enabled"), (1, self.registry.REG_DWORD))
        self.assertIn("FrameGenerationMode", app.status.get())

    def test_bad_profile_backend_shows_fg_off_without_touching_saved_values(self):
        app = self.app()
        store = app.profile_store
        store.save(self.executable, {WEIGHTS: 2, "FrameGenerationMode": 4})
        path = store.path(self.executable)
        self.registry.keys[path]["FrameGenerationBackend"] = ("invalid", self.registry.REG_SZ)
        app.load_scope(self.executable)
        self.assertEqual(app.frame_generation.get(), "Off")
        self.assertIn("FrameGenerationBackend", app.status.get())
        self.assertEqual(app.nr_weights.get(), "StrongB FF7R")
        self.assertEqual(store._read(path, "FrameGenerationMode"), (4, self.registry.REG_DWORD))
        self.assertEqual(store._read(path, "FrameGenerationBackend"), ("invalid", self.registry.REG_SZ))
        with self.assertRaises(ValueError):
            store.load(self.executable)
        app.reset_defaults()
        self.assertFalse(app.profile_fg_invalid)
        self.assertEqual(app.nr_weights.get(), "Stock B")
        self.assertEqual(str(app.fg_selector.cget("state")), "readonly")

    def test_reverted_other_edit_preserves_inheritance_when_saving_weights(self):
        app = self.app()
        store = app.profile_store
        store.save(None, {"DLSSNR_Enabled": 1, "DLSSNR_Intensity": 88, "FrameGenerationMode": 3})
        app.load_scope(self.executable)
        app.variables[1].set(80)
        app.save(1, app.variables[1])
        self.assertTrue(app.profile_dirty)
        app.variables[1].set(88)
        app.save(1, app.variables[1])
        self.assertFalse(app.profile_dirty)
        app.nr_weights_selector.set("StrongB NBA")
        app.nr_weights_selector.event_generate("<<ComboboxSelected>>")
        self.assertTrue(app.save_profile())
        path = store.path(self.executable)
        self.assertIsNone(store._read(path, "DLSSNR_Intensity"))
        self.assertIsNone(store._read(path, "FrameGenerationMode"))
        self.assertEqual(store._read(path, WEIGHTS), (1, self.registry.REG_DWORD))

    def test_reverted_weight_draft_does_not_pin_unrelated_fields(self):
        app = self.app()
        store = app.profile_store
        store.save(self.executable, {WEIGHTS: 3})
        path = store.path(self.executable)
        before = self.registry.keys[path].copy()
        app.load_scope(self.executable)
        app.nr_weights_selector.set("StrongB NBA")
        app.nr_weights_selector.event_generate("<<ComboboxSelected>>")
        self.assertTrue(app.profile_dirty)
        app.nr_weights_selector.set("FP8 Two-pass-in-one")
        app.nr_weights_selector.event_generate("<<ComboboxSelected>>")
        self.assertFalse(app.profile_dirty)
        self.assertTrue(app.save_profile())
        self.assertEqual(self.registry.keys[path], before)

    def test_malformed_nr_appearance_allows_safe_weight_edit(self):
        app = self.app()
        store = app.profile_store
        store.save(self.executable, {WEIGHTS: 3, "DLSSNR_Enabled": 1, "FrameGenerationMode": 2})
        path = store.path(self.executable)
        self.registry.keys[path]["DLSSNR_Style"] = (99, self.registry.REG_DWORD)
        before = self.registry.keys[path].copy()
        app.load_scope(self.executable)
        self.assertTrue(app.profile_valid)
        self.assertFalse(app.enabled.get())
        self.assertEqual(app.nr_weights.get(), "FP8 Two-pass-in-one")
        self.assertEqual(app.frame_generation.get(), "OFXR 2×")
        self.assertIn("DLSSNR_Style", app.status.get())
        self.assertEqual(str(app.nr_weights_selector.cget("state")), "readonly")
        self.assertFalse(app.save_profile())
        app.nr_weights_selector.set("Stock B")
        app.nr_weights_selector.event_generate("<<ComboboxSelected>>")
        self.assertTrue(app.save_profile())
        self.assertEqual(self.registry.keys[path], before | {WEIGHTS: (0, self.registry.REG_DWORD)})
