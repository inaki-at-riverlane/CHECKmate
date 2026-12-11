# -*- Python -*-

import os

import lit.formats

from lit.llvm import llvm_config

config.name = "CHECKmate"
config.test_format = lit.formats.ShTest()
config.suffixes = [".test"]
config.excludes = ["Inputs", "CMakeLists.txt"]

config.test_source_root = os.path.dirname(__file__)
config.test_exec_root = os.path.join(config.checkmate_obj_root, "test")

llvm_config.use_default_substitutions()

# CHECKmate is built into the LLVM tools directory, next to FileCheck & co.
llvm_config.add_tool_substitutions(["CHECKmate", "split-file"], [config.llvm_tools_dir])

# For tests that need files the split-file tool cannot produce, e.g. with CRLF
# line endings; see Inputs/rewrite.py.
config.substitutions.append(("%python", '"%s"' % config.python_executable))
