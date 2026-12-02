"""Run the Windows preview helper with a read-only stdout handle."""

import subprocess
import sys


def main(executable: str, settings: str) -> None:
    """Verify that an unwritable stdout turns a valid preview into exit 70."""
    try:
        with open(settings, "rb") as read_only_stdout:
            completed = subprocess.run(
                [executable, "migration-preview", "--format", "sunshine", "--settings", settings],
                stdout=read_only_stdout,
                stderr=subprocess.PIPE,
                check=False,
                timeout=15,
            )
    except (OSError, subprocess.SubprocessError):
        raise SystemExit("The preview subprocess could not run for the output test.") from None

    if completed.returncode != 70 or completed.stderr:
        raise SystemExit("Unwritable stdout did not return the expected internal failure.")
    print("unwritable-stdout passed")


if __name__ == "__main__":
    main(*sys.argv[1:])
