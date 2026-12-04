"""The GPU scene renderer's source files, read as one logical text.

Source-reading tests use this module instead of opening scene_render_gpu.c
directly, so they keep working when the renderer is split into several files.
The renderer files are, in this order:

    scene_render_gpu.c
    scene_render_gpu_*.c      (sorted by name)
    scene_render_gpu_*.h      (sorted by name; scene_render_gpu_internal.h)
    scene_render_gpu.h

Files that do not exist are skipped, so the same code reads the single-file
layout and any split layout.

API:

    sources = load()                  # RendererSources for the default folder
    sources.text                      # all files joined with "\\n", unchanged
    sources.code                      # the same text with comments, string and
                                      # character literals and preprocessor
                                      # lines blanked (same length and offsets)
    sources.file_text(name)           # one file by name, e.g. "scene_render_gpu.h"
    sources.function(signature)       # the one function definition whose header
                                      # contains `signature` (comments ignored);
                                      # AssertionError when none or several match
    sources.function_body(signature)  # its body without the outer braces
    sources.function_file(signature)  # the name of the file that holds it
    sources.function_named(name)      # the one definition named `name`
    sources.functions                 # every top-level function definition
    sources.blocks                    # every other braced top-level item
                                      # (struct, enum, initialized table)
    sources.function_at(offset)       # the function around an offset of `text`
                                      # (offsets of `text` and `code` agree)
    sources.calls(name)               # the argument text of every call of `name`
    sources.struct_body(name)         # the text inside `struct name { ... }`
    sources.pipeline_members()        # SDL_GPUGraphicsPipeline * members of
                                      # struct SceneRendererGPU

The folder defaults to PROJECTS/ROLLER of this repository. The environment
variable ROLLER_GPU_RENDERER_SOURCES names another folder; load(root) takes
one directly. Both exist to check the tests against a copy of the renderer
files in a different layout.

The function parser is a brace matcher over the blanked code. It does not
evaluate preprocessor conditionals: a function whose braces differ between
#if branches would be read wrongly. The renderer has none today; an unbalanced
file raises an AssertionError instead of returning a wrong body.
"""

from __future__ import annotations

from dataclasses import dataclass
from functools import lru_cache
import os
from pathlib import Path
import re


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ROOT = REPOSITORY_ROOT / "PROJECTS" / "ROLLER"
ROOT_ENVIRONMENT_VARIABLE = "ROLLER_GPU_RENDERER_SOURCES"


def source_root(root: Path | str | None = None) -> Path:
    if root is not None:
        return Path(root)
    override = os.environ.get(ROOT_ENVIRONMENT_VARIABLE)
    return Path(override) if override else DEFAULT_ROOT


def source_files(root: Path | str | None = None) -> list[Path]:
    folder = source_root(root)
    files = [folder / "scene_render_gpu.c"]
    files += sorted(folder.glob("scene_render_gpu_*.c"))
    files += sorted(folder.glob("scene_render_gpu_*.h"))
    files.append(folder / "scene_render_gpu.h")
    return [path for path in files if path.is_file()]


def mask_code(text: str) -> str:
    """Blanks comments, string and character literals (keeping the quotes)
    and preprocessor lines with spaces. Newlines and offsets are kept."""
    out = list(text)
    length = len(text)

    def blank(start: int, end: int) -> None:
        for index in range(start, min(end, length)):
            if out[index] != "\n":
                out[index] = " "

    index = 0
    line_start = True
    while index < length:
        char = text[index]
        if char == "\n":
            line_start = True
            index += 1
            continue
        if line_start and char in " \t":
            index += 1
            continue
        if line_start and char == "#":
            end = index
            while end < length:
                if text.startswith("/*", end):
                    close = text.find("*/", end + 2)
                    end = length if close < 0 else close + 2
                    continue
                if text[end] == "\n":
                    if text[end - 1] == "\\":
                        end += 1
                        continue
                    break
                end += 1
            blank(index, end)
            index = end
            continue
        line_start = False
        if text.startswith("//", index):
            end = text.find("\n", index)
            end = length if end < 0 else end
            blank(index, end)
            index = end
            continue
        if text.startswith("/*", index):
            close = text.find("*/", index + 2)
            end = length if close < 0 else close + 2
            blank(index, end)
            index = end
            continue
        if char in "\"'":
            end = index + 1
            while end < length and text[end] != char and text[end] != "\n":
                end += 2 if text[end] == "\\" else 1
            blank(index + 1, end)
            index = end + 1
            continue
        index += 1
    return "".join(out)


def matching_close(code: str, open_index: int, opening: str = "{", closing: str = "}") -> int:
    """The index of the bracket that closes the one at open_index in blanked code."""
    depth = 0
    for index in range(open_index, len(code)):
        if code[index] == opening:
            depth += 1
        elif code[index] == closing:
            depth -= 1
            if depth == 0:
                return index
    raise AssertionError(f"unbalanced {opening!r} at offset {open_index}")


@dataclass(frozen=True)
class Function:
    name: str
    file: str
    header: str      # blanked code from the previous top-level item to "{"
    start: int       # offset of the header in the logical text
    open_brace: int  # offset of "{" in the logical text
    close_brace: int  # offset of the matching "}" in the logical text
    body: str        # original text between the braces


@dataclass(frozen=True)
class TopLevelBlock:
    """A braced top-level item that is not a function (struct, initializer)."""
    name: str | None
    file: str
    header: str
    text: str


def _parse_file(name: str, text: str, code: str, base: int):
    functions: list[Function] = []
    blocks: list[TopLevelBlock] = []
    header_start = 0
    index = 0
    while index < len(code):
        char = code[index]
        if char == ";":
            header_start = index + 1
        elif char == "}":
            raise AssertionError(f"{name}: unbalanced '}}' at offset {index}")
        elif char == "{":
            close = matching_close(code, index)
            header = code[header_start:index]
            stripped = header.rstrip()
            if stripped.endswith(")"):
                open_paren = len(stripped) - 1
                depth = 0
                while open_paren >= 0:
                    if stripped[open_paren] == ")":
                        depth += 1
                    elif stripped[open_paren] == "(":
                        depth -= 1
                        if depth == 0:
                            break
                    open_paren -= 1
                found = re.search(r"(\w+)\s*$", stripped[:open_paren])
                if not found:
                    raise AssertionError(f"{name}: no function name before offset {index}")
                functions.append(
                    Function(
                        name=found.group(1),
                        file=name,
                        header=header,
                        start=base + header_start,
                        open_brace=base + index,
                        close_brace=base + close,
                        body=text[index + 1 : close],
                    )
                )
                header_start = close + 1
            else:
                found = re.search(r"(\w+)\s*(?:\[[^\]]*\]\s*)*=\s*$", stripped) or re.search(
                    r"(\w+)\s*$", stripped
                )
                blocks.append(
                    TopLevelBlock(
                        name=found.group(1) if found else None,
                        file=name,
                        header=header,
                        text=text[header_start : close + 1],
                    )
                )
            index = close + 1
            continue
        index += 1
    return functions, blocks


class RendererSources:
    def __init__(self, root: Path | str | None = None) -> None:
        self.root = source_root(root)
        self.files = source_files(self.root)
        if not any(path.name == "scene_render_gpu.c" for path in self.files):
            raise AssertionError(f"scene_render_gpu.c not found in {self.root}")
        self._texts: dict[str, str] = {}
        self.functions: list[Function] = []
        self.blocks: list[TopLevelBlock] = []
        texts: list[str] = []
        codes: list[str] = []
        base = 0
        for path in self.files:
            text = path.read_text(encoding="utf-8", errors="replace")
            code = mask_code(text)
            self._texts[path.name] = text
            functions, blocks = _parse_file(path.name, text, code, base)
            self.functions += functions
            self.blocks += blocks
            texts.append(text)
            codes.append(code)
            base += len(text) + 1
        self.text = "\n".join(texts)
        self.code = "\n".join(codes)

    @property
    def file_names(self) -> list[str]:
        return [path.name for path in self.files]

    def file_text(self, name: str) -> str:
        return self._texts[name]

    def function(self, signature: str) -> Function:
        matches = [function for function in self.functions if signature in function.header]
        if len(matches) != 1:
            where = [f"{function.file}:{function.name}" for function in matches]
            raise AssertionError(
                f"expected one definition containing {signature!r} in "
                f"{self.file_names}, found {len(matches)}: {where}"
            )
        return matches[0]

    def function_body(self, signature: str) -> str:
        return self.function(signature).body

    def function_file(self, signature: str) -> str:
        return self.function(signature).file

    def function_named(self, name: str) -> Function:
        matches = [function for function in self.functions if function.name == name]
        if len(matches) != 1:
            raise AssertionError(f"expected one definition of {name}, found {len(matches)}")
        return matches[0]

    def function_at(self, offset: int) -> Function | None:
        for function in self.functions:
            if function.open_brace < offset < function.close_brace:
                return function
        return None

    def calls(self, name: str) -> list[str]:
        """The argument text of every call of `name` outside its definitions."""
        arguments = []
        for match in re.finditer(rf"\b{re.escape(name)}\s*\(", self.code):
            open_paren = match.end() - 1
            close = matching_close(self.code, open_paren, "(", ")")
            after = self.code[close + 1 :].lstrip()
            if after.startswith("{"):
                continue  # a definition
            if after.startswith(";") and self.function_at(match.start()) is None:
                continue  # a prototype
            arguments.append(self.text[open_paren + 1 : close])
        return arguments

    def struct_body(self, name: str) -> str:
        match = re.search(rf"\bstruct\s+{re.escape(name)}\s*\{{", self.code)
        if not match:
            raise AssertionError(f"struct {name} not found in {self.file_names}")
        open_brace = match.end() - 1
        return self.text[open_brace + 1 : matching_close(self.code, open_brace)]

    def pipeline_members(self) -> list[str]:
        struct = mask_code(self.struct_body("SceneRendererGPU"))
        return re.findall(r"SDL_GPUGraphicsPipeline\s*\*\s*(\w+)\s*;", struct)


@lru_cache(maxsize=None)
def _load(root: str) -> RendererSources:
    return RendererSources(root)


def load(root: Path | str | None = None) -> RendererSources:
    return _load(str(source_root(root)))
