"""静态检查：每个脚本都能编译、没有未定义的名字、只用标准库(skill 不能依赖要 pip 装的包)"""
import ast
import builtins
import dis
import glob
import os
import sys
import types
import unittest

from support import SCRIPTS

LOCAL = {"mcu_common", "flm"}  # skill 自己的模块


def source(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def scripts():
    return sorted(glob.glob(os.path.join(SCRIPTS, "*.py")))


def defined_names(tree):
    names = set(dir(builtins)) | {"__file__", "__name__", "__doc__"}
    for node in ast.walk(tree):
        if isinstance(node, (ast.FunctionDef, ast.ClassDef)):
            names.add(node.name)
        elif isinstance(node, ast.Import):
            names |= {(a.asname or a.name).split(".")[0] for a in node.names}
        elif isinstance(node, ast.ImportFrom):
            names |= {a.asname or a.name for a in node.names}
        elif isinstance(node, ast.Name) and isinstance(node.ctx, ast.Store):
            names.add(node.id)
        elif isinstance(node, ast.ExceptHandler) and node.name:
            names.add(node.name)
        elif isinstance(node, ast.Global):
            names |= set(node.names)
    return names


def loaded_globals(code):
    out = set()
    for ins in dis.get_instructions(code):
        if ins.opname in ("LOAD_GLOBAL", "LOAD_NAME"):
            out.add(ins.argval)
    for c in code.co_consts:
        if isinstance(c, types.CodeType):
            out |= loaded_globals(c)
    return out


class Static(unittest.TestCase):
    def test_compile_and_names(self):
        for path in scripts():
            with self.subTest(os.path.basename(path)):
                src = source(path)
                code = compile(src, path, "exec")
                undefined = loaded_globals(code) - defined_names(ast.parse(src))
                self.assertEqual(undefined, set(), "用到了没定义的名字")

    @unittest.skipUnless(hasattr(sys, "stdlib_module_names"), "要 Python 3.10+ 才能列出标准库")
    def test_stdlib_only(self):
        for path in scripts():
            tree = ast.parse(source(path))
            for node in ast.walk(tree):
                if isinstance(node, ast.Import):
                    mods = [a.name.split(".")[0] for a in node.names]
                elif isinstance(node, ast.ImportFrom) and node.level == 0:
                    mods = [node.module.split(".")[0]]
                else:
                    continue
                for mod in mods:
                    with self.subTest(os.path.basename(path), module=mod):
                        self.assertTrue(mod in sys.stdlib_module_names or mod in LOCAL, "不是标准库：%s" % mod)


if __name__ == "__main__":
    unittest.main()
