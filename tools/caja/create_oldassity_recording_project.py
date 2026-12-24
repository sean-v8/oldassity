"""Caja background and folder action for an Oldassity recording project."""

import os

import gi

gi.require_version("Caja", "2.0")
from gi.repository import Caja, Gio, GLib, GObject


class OldassityRecordingProject(GObject.GObject, Caja.MenuProvider):
    def get_background_items(self, window, folder):
        return self._menu_items(folder)

    def get_file_items(self, window, files):
        return self._menu_items(files[0]) if len(files) == 1 else []

    def _menu_items(self, folder):
        if not folder.is_directory():
            return []
        path = Gio.File.new_for_uri(folder.get_uri()).get_path()
        launcher = GLib.find_program_in_path("oldassity")
        if not path or not os.path.isdir(path) or not launcher:
            return []
        item = Caja.MenuItem(
            name="Oldassity::CreateRecordingProject",
            label="Create Oldassity Recording Project Here",
            tip="Create or open the recording project in this folder",
            icon="oldassity",
        )
        item.connect("activate", self._launch, launcher, path)
        return [item]

    def _launch(self, item, launcher, path):
        Gio.Subprocess.new(
            [launcher, "--recording-project=" + path], Gio.SubprocessFlags.NONE
        )
