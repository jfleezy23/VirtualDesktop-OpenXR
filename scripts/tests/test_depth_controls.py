"""Depth requests stay independent of FG multiplier, backend and NR settings."""
import tkinter as tk
from pathlib import Path
import re
import unittest
from unittest import mock

from test_fg_controls import Registry, gui


DEPTH = "FrameGenerationDepthMode"


class DepthContractTests(unittest.TestCase):
    def test_absent_controls_request_matches_the_host_profile_schema(self):
        header = Path(__file__).resolve().parents[2] / "virtualdesktop-openxr/game_profiles.h"
        rule = re.search(
            r'\{"FrameGenerationDepthMode",\s*L"FrameGenerationDepthMode",\s*(\d+),\s*(\d+),\s*(\d+)\}',
            header.read_text(encoding="utf-8-sig"),
        )
        self.assertIsNotNone(rule, "Host depth request rule is missing from the shared profile schema")
        fallback, minimum, maximum = map(int, rule.groups())
        registry = Registry()
        with mock.patch.object(gui, "winreg", registry):
            self.assertEqual(gui.read_frame_generation_depth_mode(), fallback,
                             "Absent Controls request disagrees with the runtime's actual schema fallback")
            self.assertEqual(gui.game_profiles.DEFAULTS[DEPTH], fallback)
            for value in range(minimum, maximum + 1):
                registry.values[DEPTH] = (value, registry.REG_DWORD)
                self.assertEqual(gui.read_frame_generation_depth_mode(), value)
        self.assertEqual(registry.writes, [], "Reading the shared defaults must not repair saved settings")


class DepthFixture(unittest.TestCase):
    def setUp(self):
        self.registry = Registry()
        for module in (gui, gui.runtime_selection, gui.game_profiles):
            patch = mock.patch.object(module, "winreg", self.registry)
            patch.start()
            self.addCleanup(patch.stop)
        self.root = tk.Tk()
        self.root.withdraw()
        self.addCleanup(self.root.destroy)

    def app(self, store=None):
        with mock.patch.object(gui.runtime_selection, "read_selection", return_value="Custom VDXR"):
            app = gui.VDXRRegistryApp(self.root, profile_store=store)
        self.assertTrue(hasattr(app, "frame_generation_depth_mode"), "Missing requested reconstruction mode")
        return app


class ControlsAuditTests(DepthFixture):
    exe = r"C:\ProfileFixtures\One\fixture.exe"

    def test_rejected_identity_is_read_only_and_can_be_left_without_saving(self):
        app = self.app()
        path = app.profile_store.path(self.exe)
        self.registry.keys[path] = {"ExecutablePath": (r"c:\unrelated.exe", self.registry.REG_SZ)}
        app.load_scope(self.exe)
        self.assertFalse(app.profile_valid)
        for widget in (app.nr_toggle, app.fg_selector, app.backend_selector, app.depth_mode_selector,
                       app.save_profile_button, app.reset_button):
            self.assertTrue(widget.instate(["disabled"]), widget)
        app.nr_toggle.invoke()
        self.assertFalse(app.profile_dirty)
        self.assertTrue(app.confirm_profile_switch())
        self.assertFalse(self.registry.writes)

    def test_interrupted_profile_can_still_reset(self):
        app = self.app()
        self.registry.keys[app.profile_store.path(self.exe)] = {}
        app.load_scope(self.exe)
        self.assertFalse(app.profile_valid)
        self.assertTrue(app.reset_button.instate(["!disabled"]))
        app.reset_button.invoke()
        self.assertTrue(app.profile_valid)

    def test_failed_profile_reload_does_not_claim_success(self):
        app = self.app()
        app.load_scope(self.exe)
        app.variables[1].set(83)
        with mock.patch.object(app.profile_store, "load", side_effect=OSError("unreadable")):
            self.assertFalse(app.save_profile())
        self.assertIn("unreadable", app.status.get())
        self.assertNotIn("setup saved", app.status.get())

    def test_return_to_globals_keeps_valid_fg_field_when_other_field_is_malformed(self):
        self.registry.values.update(FrameGenerationMode=(3, 4), FrameGenerationBackend=(9, 4))
        app = self.app()
        self.assertEqual(app.frame_generation.get(), "OFXR 3×")
        app.load_scope(self.exe)
        app.load_scope(None)
        self.assertEqual(app.frame_generation.get(), "OFXR 3×")
        self.assertIn("invalid", app.status.get().lower())
        self.registry.values.update(FrameGenerationMode=(1, 4), FrameGenerationBackend=(1, 4))
        app.load_scope(None)
        self.assertEqual(app.frame_generation_backend.get(), "FidelityFX (full resolution)")
        self.assertFalse(self.registry.writes)

    def test_live_discovery_error_survives_refresh(self):
        app = self.app()
        with mock.patch.object(app.live_worker, "latest", return_value=([], "Live discovery unavailable")):
            app.root.after_cancel(app.live_poll_id)
            app.poll_live_status()
        app.update_runtime_controls()
        self.assertIn("Live discovery unavailable", app.live_text.get())

    def test_explicit_repair_of_same_depth_default_after_reverting_weights(self):
        with mock.patch.object(gui.runtime_selection, "host_features", return_value={"nr_weights"}, create=True):
            app = self.app()
            store = app.profile_store
            store.save(self.exe, {"DLSSNR_Weights": 1})
            path = store.path(self.exe)
            self.registry.keys[path][DEPTH] = (9, 4)
            app.load_scope(self.exe)
            for label in ("Stock B", "StrongB NBA"):
                app.nr_weights_selector.set(label)
                app.nr_weights_selector.event_generate("<<ComboboxSelected>>")
            self.assertFalse(app.profile_dirty)
            app.depth_mode_selector.event_generate("<<ComboboxSelected>>")
            self.assertTrue(app.profile_dirty)
            self.assertTrue(app.save_profile())
            self.assertEqual(store._read(path, DEPTH), (1, 4))
            self.assertEqual(store._read(path, "DLSSNR_Weights"), (1, 4))

    def test_explicit_medium_repair_saved_even_alongside_weight_change(self):
        with mock.patch.object(gui.runtime_selection, "host_features", return_value={"nr_weights"}, create=True):
            app = self.app()
            store = app.profile_store
            store.save(self.exe, {})
            path = store.path(self.exe)
            preset = gui.game_profiles.NVIDIA_FLOW_PRESET
            self.registry.keys[path][preset] = (9, 4)
            app.load_scope(self.exe)
            app.nvidia_flow_preset_selector.event_generate("<<ComboboxSelected>>")
            app.nr_weights_selector.set("StrongB NBA")
            app.nr_weights_selector.event_generate("<<ComboboxSelected>>")
            self.assertTrue(app.save_profile())
            self.assertEqual(store._read(path, preset), (0, 4))
            self.assertEqual(store._read(path, "DLSSNR_Weights"), (1, 4))
            self.assertIsNone(store._read(path, "DLSSNR_Intensity"))

    def test_auto_supported_and_old_weights_preserved(self):
        with mock.patch.object(gui.runtime_selection, "host_features", return_value={"auto_fg"}, create=True):
            app = self.app()
            self.assertIn("Auto (experimental)", app.fg_selector.cget("values"))
            app.fg_selector.set("Auto (experimental)")
            app.fg_selector.event_generate("<<ComboboxSelected>>")
            self.assertEqual(self.registry.values["FrameGenerationMode"], (5, 4))
            app.profile_store.save(self.exe, {"DLSSNR_Weights": 2})
            app.load_scope(self.exe)
            self.assertEqual(app.frame_generation.get(), "Auto (experimental)")
            self.assertTrue(app.nr_weights_selector.instate(["disabled"]))
            app.variables[1].set(66)
            self.assertTrue(app.save_profile())
            values, sources = app.profile_store.load(self.exe)
            self.assertEqual(values["DLSSNR_Weights"], 2)
            self.assertEqual(values["FrameGenerationMode"], 5)
            self.assertEqual(sources["FrameGenerationMode"], "profile")

    def test_fixed_four_can_override_auto_with_nr_off_or_on(self):
        self.registry.values["FrameGenerationMode"] = (5, 4)
        before = self.registry.values.copy()
        with mock.patch.object(gui.runtime_selection, "host_features", return_value={"auto_fg", "nr_weights"}):
            app = self.app()
            for nr in (0, 1):
                with self.subTest(nr=nr):
                    app.profile_store.save(self.exe, {"DLSSNR_Enabled": nr})
                    app.load_scope(self.exe)
                    self.assertEqual(app.frame_generation.get(), gui.AUTO_LABEL)
                    self.assertIn("OFXR 4×", app.fg_selector.cget("values"))
                    app.fg_selector.set("OFXR 4×")
                    app.fg_selector.event_generate("<<ComboboxSelected>>")
                    self.assertTrue(app.save_profile())
                    values, _ = app.profile_store.load(self.exe)
                    self.assertEqual((values["FrameGenerationMode"], values["DLSSNR_Enabled"]), (4, nr))
                    self.assertEqual(self.registry.values, before)
                    app.profile_store.reset(self.exe)

    def test_unsupported_auto_preserved_without_saving_or_pinning_it(self):
        with mock.patch.object(gui.runtime_selection, "host_features", return_value=set(), create=True):
            self.registry.values.update(FrameGenerationMode=(5, 4))
            app = self.app()
            self.assertNotIn("Auto (experimental)", app.fg_selector.cget("values"))
            self.assertIn("Auto", app.frame_generation.get())
            app.load_scope(self.exe)
            self.assertTrue(app.nr_weights_selector.instate(["disabled"]))
            self.assertIn("Auto", app.runtime_features_note.get())
            app.variables[1].set(83)
            self.assertTrue(app.save_profile())
            self.assertIsNone(app.profile_store._read(app.profile_store.path(self.exe), "FrameGenerationMode"))
            self.assertEqual(self.registry.values["FrameGenerationMode"], (5, 4))
            app.fg_selector.set("OFXR 2×")
            app.fg_selector.event_generate("<<ComboboxSelected>>")
            self.assertTrue(app.save_profile())
            self.assertEqual(app.profile_store.load(self.exe)[0]["FrameGenerationMode"], 2)

    def test_unsupported_weight_does_not_prompt_an_impossible_selection(self):
        with mock.patch.object(gui.runtime_selection, "host_features", return_value={"auto_fg"}):
            app = self.app()
            app.profile_store.save(self.exe, {})
            self.registry.keys[app.profile_store.path(self.exe)]["DLSSNR_Weights"] = ("bad", 1)
            app.load_scope(self.exe)
            self.assertIn("DLSSNR_Weights", app.status.get())
            self.assertNotIn("Choose a value", app.status.get())
            self.assertTrue(app.nr_weights_selector.instate(["disabled"]))

    def test_switching_hosts_refreshes_choices_and_preserves_existing_values(self):
        with mock.patch.object(gui.runtime_selection, "host_features", return_value={"auto_fg"}) as features, \
                mock.patch.object(gui.runtime_selection, "write_selection", return_value=False):
            app = self.app()
            app.profile_store.save(self.exe, {"FrameGenerationMode": 5})
            app.load_scope(self.exe)
            app.runtime_selection.set(gui.runtime_selection.STOCK_LABEL)
            app.on_runtime_changed()
            self.assertTrue(app.fg_selector.instate(["disabled"]))
            features.return_value = {"nr_weights"}
            app.runtime_selection.set(gui.runtime_selection.CUSTOM_LABEL)
            app.on_runtime_changed()
            self.assertTrue(app.nr_weights_selector.instate(["readonly"]))
            self.assertNotIn(gui.AUTO_LABEL, app.fg_selector.cget("values"))
            self.assertIn("Auto", app.runtime_features_note.get())
            app.fg_selector.set("OFXR 3×")
            app.fg_selector.event_generate("<<ComboboxSelected>>")
            self.assertNotIn("Auto", app.runtime_features_note.get())
            self.assertEqual(app.profile_store.load(self.exe)[0]["FrameGenerationMode"], 5)

    def test_global_auto_rechecks_support_at_write_time(self):
        with mock.patch.object(gui.runtime_selection, "host_features", return_value={"auto_fg"}) as features:
            app = self.app()
            features.return_value = set()
            app.fg_selector.set(gui.AUTO_LABEL)
            app.fg_selector.event_generate("<<ComboboxSelected>>")
            self.assertFalse(self.registry.writes)
            self.assertEqual(app.frame_generation.get(), "Off")
            self.assertNotIn(gui.AUTO_LABEL, app.fg_selector.cget("values"))

    def test_runtime_changed_while_editing_prevents_new_auto_write(self):
        with mock.patch.object(gui.runtime_selection, "host_features", return_value={"auto_fg"}, create=True) as features:
            app = self.app()
            app.load_scope(self.exe)
            app.fg_selector.set("Auto (experimental)")
            app.fg_selector.event_generate("<<ComboboxSelected>>")
            features.return_value = set()
            self.assertFalse(app.save_profile())
            self.assertFalse(self.registry.writes)
            self.assertTrue(app.profile_dirty)

class DepthControlsTests(DepthFixture):
    def test_absent_setting_requests_depth_assist_without_startup_writes(self):
        app = self.app()
        self.assertEqual(app.frame_generation_depth_mode.get(), "Depth assist")
        self.assertEqual(self.registry.writes, [])

    def test_three_requests_write_only_the_depth_dword_in_the_64bit_view(self):
        self.registry.values.update({"FrameGenerationMode": (3, 4), "FrameGenerationBackend": (1, 4),
                                     "DLSSNR_Style": (2, 4), "DLSSNR_Intensity": (89, 4)})
        original = self.registry.values.copy()
        app = self.app()
        for label, value in (("Standard", 0), ("Depth assist", 1), ("Depth reconstruction (experimental)", 2)):
            app.frame_generation_depth_mode.set(label)
            app.depth_mode_selector.event_generate("<<ComboboxSelected>>")
            self.assertEqual(self.registry.values[DEPTH], (value, 4))
            self.assertIn("next game launch", app.status.get().lower())
            self.assertNotIn("active", app.status.get().lower())
        self.assertEqual({key: self.registry.values[key] for key in original}, original)
        self.assertEqual([name for name, _, _ in self.registry.writes], [DEPTH] * 3)
        self.assertTrue(all(access & 256 for _, access in self.registry.access))

    def test_invalid_types_and_values_are_rejected_before_writing(self):
        self.assertTrue(callable(getattr(gui, "read_frame_generation_depth_mode", None)), "Missing depth reader")
        self.assertTrue(callable(getattr(gui, "write_frame_generation_depth_mode", None)), "Missing depth writer")
        for value in (-1, 3, 99, True, False, 1.0, "2"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                gui.write_frame_generation_depth_mode(value)
        for stored in ((-1, 4), (3, 4), (True, 4), (1.0, 4), ("2", 1), (2, 1)):
            self.registry.values[DEPTH] = stored
            with self.subTest(stored=stored), self.assertRaises(ValueError):
                gui.read_frame_generation_depth_mode()
        self.assertEqual(self.registry.writes, [])

    def test_bad_global_depth_preserves_valid_nr_and_other_fg_selections(self):
        self.registry.values.update({DEPTH: (99, 4), "FrameGenerationMode": (4, 4),
                                     "FrameGenerationBackend": (1, 4), "DLSSNR_Style": (2, 4),
                                     "DLSSNR_Intensity": (89, 4), "DLSSNR_LocalToneStrength": (33, 4)})
        app = self.app()
        for scope in (None, r"C:\ProfileFixtures\One\fixture.exe", None):
            app.load_scope(scope)
            self.assertTrue(app.enabled.get())
            self.assertEqual([v.get() for v in app.variables[:3]], [2, 89, 33])
            self.assertEqual(app.frame_generation.get(), "OFXR 4×")
            self.assertEqual(app.frame_generation_backend.get(), "FidelityFX (full resolution)")
            self.assertEqual(app.frame_generation_depth_mode.get(), "Depth assist")
            self.assertIn("invalid", app.status.get().lower())
            self.assertIn(DEPTH, app.status.get())
        self.assertEqual(self.registry.writes, [])

    def test_permission_failure_restores_the_saved_depth_request(self):
        self.registry.values[DEPTH] = (0, 4)
        app = self.app()
        self.registry.denied = True
        app.frame_generation_depth_mode.set("Depth reconstruction (experimental)")
        app.on_frame_generation_depth_mode_changed()
        self.assertEqual(app.frame_generation_depth_mode.get(), "Standard")
        self.assertEqual(self.registry.values[DEPTH], (0, 4))
        self.assertIn("administrator", app.status.get().lower())

    def test_readback_mismatch_does_not_claim_the_depth_request_was_saved(self):
        app = self.app()
        with mock.patch.object(self.registry, "SetValueEx", return_value=None):
            app.frame_generation_depth_mode.set("Standard")
            app.on_frame_generation_depth_mode_changed()
        self.assertEqual(app.frame_generation_depth_mode.get(), "Depth assist")
        self.assertIn("error", app.status.get().lower())

    def test_unsupported_backend_keeps_reconstruction_requested_and_explains_fallback(self):
        self.registry.values.update({DEPTH: (2, 4), "FrameGenerationBackend": (1, 4)})
        app = self.app()
        self.assertEqual(app.frame_generation_depth_mode.get(), "Depth reconstruction (experimental)")
        self.assertIn("unsupported", app.depth_mode_feedback.get().lower())
        self.assertIn("standard fg", app.depth_mode_feedback.get().lower())
        self.assertEqual(self.registry.writes, [])
        app.frame_generation_backend.set("NVIDIA (default)")
        app.on_frame_generation_backend_changed()
        self.assertIn("requires usable depth", app.depth_mode_feedback.get().lower())
        self.assertIn("nvidia", app.depth_mode_feedback.get().lower())
        self.assertEqual(self.registry.values[DEPTH], (2, 4))
        app.reset_defaults()
        self.assertEqual(app.frame_generation_depth_mode.get(), "Depth reconstruction (experimental)")
        self.assertNotIn(DEPTH, [name for name, _, _ in self.registry.writes])

    def test_fidelityfx_depth_assist_explains_the_same_standard_fallback(self):
        self.registry.values.update({DEPTH: (1, 4), "FrameGenerationBackend": (1, 4)})
        app = self.app()
        self.assertEqual(app.frame_generation_depth_mode.get(), "Depth assist")
        self.assertIn("unsupported", app.depth_mode_feedback.get().lower())
        self.assertIn("standard fg", app.depth_mode_feedback.get().lower())
        self.assertEqual(self.registry.writes, [])
        app.frame_generation_depth_mode.set("Standard")
        app.update_depth_mode_feedback()
        self.assertNotIn("unsupported", app.depth_mode_feedback.get().lower())


class DepthProfileTests(DepthFixture):
    def setUp(self):
        super().setUp()
        self.store = gui.game_profiles.ProfileStore(self.registry.HKEY_CURRENT_USER, r"Software\DepthProfileFixtures")
        self.exe = r"C:\ProfileFixtures\One\fixture.exe"

    def test_global_reconstruction_is_inherited_but_explicit_game_choices_are_preserved(self):
        self.store.save(None, {DEPTH: 2, "FrameGenerationMode": 4, "DLSSNR_Enabled": 1})
        for mode in (0, 1, 2):
            self.store.save(self.exe, {DEPTH: mode, "DLSSNR_Intensity": 89})
            before = len(self.registry.writes)
            app = self.app(self.store)
            app.load_scope(self.exe)
            values, sources = self.store.load(self.exe)
            self.assertEqual(values[DEPTH], mode)
            self.assertEqual(sources[DEPTH], "profile")
            self.assertEqual(values["FrameGenerationMode"], 4)
            self.assertEqual(values["DLSSNR_Enabled"], 1)
            self.assertEqual(values["DLSSNR_Intensity"], 89)
            self.assertEqual(len(self.registry.writes), before)
        self.store.reset(self.exe)
        values, sources = self.store.load(self.exe)
        self.assertEqual((values[DEPTH], sources[DEPTH]), (2, "global"))

    def test_old_complete_profile_inherits_depth_assist_then_save_locks_the_new_field(self):
        old_setup = {"DLSSNR_Enabled": 1, "DLSSNR_Style": 2, "DLSSNR_Intensity": 89,
                     "DLSSNR_LocalToneStrength": 33, "DLSSNR_LocalStructureStrength": 70,
                     "DLSSNR_SkinStructureStrength": 50, "FoveationSize": 100,
                     "DLSSNR_ProcessingResolution": 100, "FrameGenerationMode": 3,
                     "FrameGenerationBackend": 1}
        self.store.save(self.exe, old_setup)
        values, sources = self.store.load(self.exe)
        self.assertEqual(values.get(DEPTH), 1, "Old profile must inherit Depth assist without resetting appearance")
        self.assertEqual(sources[DEPTH], "default")
        app = self.app(self.store)
        app.load_scope(self.exe)
        self.assertTrue(app.save_profile())
        self.store.save(None, {DEPTH: 0})
        values, sources = self.store.load(self.exe)
        self.assertEqual(values[DEPTH], 1)
        self.assertEqual({key: values[key] for key in old_setup}, old_setup)
        self.assertEqual(sources.pop(gui.game_profiles.NR_WEIGHTS), "default")
        self.assertEqual(set(sources.values()), {"profile"})
        app.reset_defaults()
        self.assertEqual(app.frame_generation_depth_mode.get(), "Standard")

    def test_all_depth_modes_roundtrip_as_independent_complete_game_drafts(self):
        self.assertIn(DEPTH, gui.game_profiles.DEFAULTS, "Depth mode is absent from the complete profile schema")
        original = dict(gui.game_profiles.GLOBAL_DEFAULTS, DLSSNR_Enabled=1, DLSSNR_Intensity=89,
                        FrameGenerationMode=4, FrameGenerationBackend=1)
        self.store.save(None, original)
        effective_globals = {**original, **gui.game_profiles.PER_GAME_DEFAULTS}
        app = self.app(self.store)
        for label, value in (("Standard", 0), ("Depth assist", 1), ("Depth reconstruction (experimental)", 2)):
            app.load_scope(self.exe)
            writes = len(self.registry.writes)
            app.frame_generation_depth_mode.set(label)
            app.on_frame_generation_depth_mode_changed()
            self.assertEqual(len(self.registry.writes), writes, "Game edits must remain drafts")
            self.assertTrue(app.profile_dirty)
            self.assertTrue(app.save_profile())
            values, sources = self.store.load(self.exe)
            self.assertEqual(values, dict(effective_globals, FrameGenerationDepthMode=value))
            self.assertEqual(sources.pop(gui.game_profiles.NR_WEIGHTS), "default")
            self.assertEqual(set(sources.values()), {"profile"})
            self.assertEqual(self.store.load()[0], effective_globals)

    def test_invalid_depth_profile_does_not_reset_nr_appearance_or_write_repairs(self):
        self.assertIn(DEPTH, gui.game_profiles.DEFAULTS, "Missing depth profile validation")
        original = dict(gui.game_profiles.DEFAULTS, DLSSNR_Enabled=1, DLSSNR_Style=2,
                        DLSSNR_Intensity=89, DLSSNR_LocalToneStrength=33,
                        DLSSNR_LocalStructureStrength=64, DLSSNR_SkinStructureStrength=48,
                        FrameGenerationMode=3, FrameGenerationBackend=1)
        self.store.save(self.exe, original)
        self.registry.keys[self.store.path(self.exe)][DEPTH] = (9, 4)
        with self.assertRaisesRegex(ValueError, DEPTH):
            self.store.load(self.exe)
        writes = len(self.registry.writes)
        app = self.app(self.store)
        app.load_scope(self.exe)
        self.assertTrue(app.enabled.get())
        self.assertEqual([v.get() for v in app.variables], [2, 89, 33, 64, 48, 100])
        self.assertEqual(app.frame_generation.get(), "OFXR 3×")
        self.assertEqual(app.frame_generation_backend.get(), "FidelityFX (full resolution)")
        self.assertIn(DEPTH, app.status.get())
        self.assertIn("invalid", app.status.get().lower())
        self.assertTrue(app.profile_valid)
        self.assertEqual(len(self.registry.writes), writes)
        for invalid in (-1, 3, True, "2", 2.0):
            with self.subTest(invalid=invalid), self.assertRaisesRegex(ValueError, DEPTH):
                self.store.save(self.exe, {"DLSSNR_Intensity": 5, DEPTH: invalid})
        self.assertEqual(len(self.registry.writes), writes)


if __name__ == "__main__":
    unittest.main()
