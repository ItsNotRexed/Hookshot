"""NVIDIA DLSS ticked by default in every Builder, with NVIDIA's license still asked before anything of NVIDIA's is
downloaded, and the RTX 20 and 30 tick (dlssg_for_sm86, a third party's) off unless ticked, with its notice first. Source
checks, without WPF, Qt or Tk:

- the Windows Builder (builder/HookshotBuilder): DlssTick starts ticked, Sm86Tick does not; Build asks NVIDIA's license
  (AskDlssLicense) before it runs anything; the saved Dlss means "ticked and accepted", DlssPending "ticked, not asked yet";
- the Python Builder (builder/py): the same, in Qt;
- the Linux Builder (builder/linux): the tick's default is on, and Build asks NVIDIA's license before dlss_args.

The update decisions (a pending tick is never a license) are run in test_builder_dlss_update.py and
test_builder_py_dlss_update.py.

python -I -B tests/test_builder_dlss_default.py
"""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


def body(text, start, end="\n    }"):
    i = text.index(start)
    return text[i:text.index(end, i)]


class WindowsBuilder(unittest.TestCase):
    xaml = (ROOT / "builder/HookshotBuilder/MainWindow.xaml").read_text(encoding="utf-8")
    cs = (ROOT / "builder/HookshotBuilder/MainWindow.xaml.cs").read_text(encoding="utf-8")

    def test_ticks(self):
        self.assertIn('x:Name="DlssTick" Style="{StaticResource Tick}" IsChecked="True" Click="DlssChanged"', self.xaml)
        self.assertIn('x:Name="Sm86Tick" Style="{StaticResource Tick}" IsChecked="False"', self.xaml)
        self.assertIn('Click="Sm86Changed"', self.xaml)

    def test_license_before_the_build(self):
        start = body(self.cs, "    async void StartBuild(")
        self.assertLess(start.index("AskDlssLicense()"), start.index("switch (mode)"))
        ask = body(self.cs, "    bool AskDlssLicense()")
        self.assertIn("MessageBox.Show(this, DlssLicense", ask)
        self.assertIn("DlssTick.IsChecked = false;", ask)
        self.assertIn("dlss: DlssTick.IsChecked == true && dlssLicenseAccepted", start)

    def test_saved_meanings(self):
        save = body(self.cs, "    void SaveSettings()")
        self.assertIn("Dlss = DlssTick.IsChecked == true && dlssLicenseAccepted,", save)
        self.assertIn("DlssPending = DlssTick.IsChecked == true && !dlssLicenseAccepted,", save)

    def test_the_enablers_notice(self):
        changed = body(self.cs, "    void Sm86Changed(")
        self.assertIn("MessageBox.Show(this, Sm86Notice", changed)
        self.assertIn("DlssTick.IsChecked = true;", changed)
        self.assertIn("github.com/sdli1995/dlssg_for_sm86", self.cs)


class PythonBuilder(unittest.TestCase):
    py = (ROOT / "builder/py/hookshot_builder/window.py").read_text(encoding="utf-8")

    def test_ticks(self):
        self.assertIn('Tick("NVIDIA DLSS (downloads NVIDIA\'s SDK under NVIDIA\'s license)", True)', self.py)
        self.assertIn('self.sm86_tick = Tick("DLSS frame generation on RTX 20 and 30', self.py)

    def test_license_before_the_build(self):
        start = body(self.py, "    def start_build(self):", "\n    def ")
        self.assertLess(start.index("self.ask_dlss_license()"), start.index('if self.mode == "update_game":'))
        self.assertIn('dlss = self.dlss_tick.isChecked() and getattr(self, "dlss_license", False)', start)

    def test_saved_meanings(self):
        save = body(self.py, "    def save_settings(self):", "\n    def ")
        self.assertIn('"Dlss": self.dlss_tick.isChecked() and license', save)
        self.assertIn('"DlssPending": self.dlss_tick.isChecked() and not license', save)


class LinuxBuilder(unittest.TestCase):
    linux = (ROOT / "builder/linux/hookshot_builder.py").read_text(encoding="utf-8")

    def test_default_on(self):
        self.assertIn('self.dlss = tk.BooleanVar(value=self.cfg.get("dlss", "1") == "1")', self.linux)

    def test_license_before_the_build(self):
        build = body(self.linux, "    def build(self):", "\n    def ")
        ask = build.index('messagebox.askyesno("NVIDIA DLSS", DLSS_LICENSE)')
        self.assertLess(build.index("not license_accepted(self.cfg)"), ask)
        self.assertLess(ask, build.index("dlss_args(True)"))


if __name__ == "__main__":
    unittest.main()
