"""Keep WSL bootstrap and runtime_py compilation on the selected Python ABI."""

import shlex

import publish


def test_wsl_interpreter_override(monkeypatch):
    args = publish.build_parser().parse_args(["--platform", "linux", "--clean"])
    monkeypatch.delenv("KIMIX_WSL_PYTHON", raising=False)
    command = shlex.split(publish._wsl_build_command(args))
    assert command[:2] == ["python3", "bootstrap.py"]
    assert "--python" not in command
    assert "--clean" in command
    interpreter = "/opt/Python with spaces/bin/python3"
    monkeypatch.setenv("KIMIX_WSL_PYTHON", interpreter)
    command = shlex.split(publish._wsl_build_command(args))
    assert command[0] == interpreter
    assert command[command.index("--python") + 1] == interpreter
