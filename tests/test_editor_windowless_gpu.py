"""Durable E1-S1/S2/S3 windowless GPU contract checks."""

from pathlib import Path
import re
import sys
import unittest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


COLOR_TARGET_FORMAT = "r->colorTargetFormat"
DEPTH_FORMAT = "SDL_GPU_TEXTUREFORMAT_D32_FLOAT"
# The one hard-coded colour format allowed: textures that the creating
# function fills with RGBA8 pixel data through SDL_UploadToGPUTexture
# (uploaded images and the HUD image). They are sampled sources, not scene
# render targets.
UPLOAD_FORMAT = "SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM"


def _block_end(code: str, open_brace: int) -> int:
    return gpu_renderer_sources.matching_close(code, open_brace)


class _FormatObject:
    """One SDL_GPUTextureCreateInfo or SDL_GPUColorTargetDescription: the
    .format and .usage values from its initializer and from later
    `name.field = value;` statements in the same function."""

    def __init__(self, sources, type_name: str, match: re.Match) -> None:
        code = sources.code
        self.type_name = type_name
        self.name = match.group("name")
        self.function = sources.function_at(match.start())
        self.formats: list[str] = []
        self.usages: list[str] = []
        initializer = ""
        if code[match.end() - 1] == "{":
            initializer = code[match.end() : _block_end(code, match.end() - 1)]
        self.formats += [
            value.strip()
            for value in re.findall(r"\.format\s*=\s*([^,}]+)", initializer)
        ]
        self.usages += re.findall(r"\.usage\s*=\s*([^,}]+)", initializer)
        if self.name and self.function:
            scope = code[match.end() : self.function.close_brace]
            name = re.escape(self.name)
            self.formats += [
                value.strip()
                for value in re.findall(rf"\b{name}\.format\s*=\s*([^;]+);", scope)
            ]
            self.usages += re.findall(rf"\b{name}\.usage\s*=\s*([^;]+);", scope)

    @property
    def where(self) -> str:
        function = self.function.name if self.function else "file scope"
        return f"{self.type_name} {self.name or '(literal)'} in {function}"


def _format_objects(sources, type_name: str) -> list[_FormatObject]:
    pattern = re.compile(
        rf"\(\s*{type_name}\s*\)\s*\{{"
        rf"|\b{type_name}\s+(?P<name>\w+)\s*(?:\[[^\]]*\]\s*)?(?:=\s*\{{|;)"
    )
    return [
        _FormatObject(sources, type_name, match)
        for match in pattern.finditer(sources.code)
    ]


def _texture_members(sources) -> set:
    struct = gpu_renderer_sources.mask_code(sources.struct_body("SceneRendererGPU"))
    return set(
        re.findall(r"SDL_GPUTexture\s*\*\s*(\w+)\s*(?:\[[^\]]*\]\s*)?;", struct)
    )


def _texture_members_named_in(sources, expression: str, function, depth: int = 0) -> set:
    """The SDL_GPUTexture * members of the renderer an expression can name,
    following local SDL_GPUTexture * variables of the same function."""
    members = set(re.findall(r"\br->(\w+)", expression)) & _texture_members(sources)
    if function is None or depth > 3:
        return members
    body = sources.code[function.open_brace : function.close_brace]
    locals_ = set(re.findall(r"\bSDL_GPUTexture\s*\*\s*(\w+)", body))
    without_members = re.sub(r"\br->\w+(?:\[[^\]]*\])?", " ", expression)
    for local in set(re.findall(r"\b[A-Za-z_]\w*\b", without_members)) & locals_:
        for value in re.findall(rf"\b{local}\s*=(?!=)\s*([^;]+);", body):
            members |= _texture_members_named_in(sources, value, function, depth + 1)
    return members


class EditorWindowlessGpuTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        roller = REPOSITORY_ROOT / "PROJECTS" / "ROLLER"
        # The GPU renderer may span several files; the helper reads them as
        # one text and finds functions in whichever file holds them.
        cls.sources = gpu_renderer_sources.load()
        cls.renderer = cls.sources.text
        cls.renderer_header = cls.sources.file_text("scene_render_gpu.h")
        cls.editor_scene = (roller / "editor_legacy_scene.c").read_text(
            encoding="utf-8"
        )
        cls.parity = (roller / "gpu_parity.c").read_text(encoding="utf-8")
        cls.workflow = (
            REPOSITORY_ROOT / ".github" / "workflows" / "ci.yml"
        ).read_text(encoding="utf-8")

        cls.renderer_struct = cls.sources.struct_body("SceneRendererGPU")
        cls.constructor = cls.sources.function_body(
            "SceneRendererGPU *scene_render_gpu_create("
        )
        cls.begin_frame = cls.sources.function_body(
            "void scene_render_gpu_begin_frame("
        )
        cls.end_frame = cls.sources.function_body(
            "static bool scene_render_gpu_end_frame_internal("
        )
        cls.ensure_offscreen = cls.sources.function_body(
            "static void ensure_offscreen_texture("
        )

    def test_all_scene_color_targets_use_the_renderer_format(self) -> None:
        self.assertIn(
            "SDL_GPUTextureFormat colorTargetFormat;", self.renderer_struct
        )

        # Every pipeline colour target is built for the renderer format.
        descriptions = _format_objects(
            self.sources, "SDL_GPUColorTargetDescription"
        )
        self.assertGreater(len(descriptions), 0)
        for description in descriptions:
            self.assertTrue(description.formats, description.where)
            self.assertEqual(
                set(description.formats),
                {COLOR_TARGET_FORMAT},
                f"{description.where} must use the renderer format",
            )

        # Every texture is either created in the renderer format, a depth
        # target, or an RGBA8 texture that receives uploaded pixels.
        textures = _format_objects(self.sources, "SDL_GPUTextureCreateInfo")
        self.assertGreater(len(textures), 0)
        for texture in textures:
            self.assertEqual(len(set(texture.formats)), 1, texture.where)
            texture_format = texture.formats[0]
            usage = " ".join(texture.usages)
            if texture_format == COLOR_TARGET_FORMAT:
                self.assertIn("COLOR_TARGET", usage, texture.where)
            elif texture_format == DEPTH_FORMAT:
                self.assertIn("DEPTH_STENCIL_TARGET", usage, texture.where)
                self.assertNotIn("COLOR_TARGET", usage, texture.where)
            else:
                self.assertEqual(
                    texture_format,
                    UPLOAD_FORMAT,
                    f"{texture.where} hard-codes a colour format",
                )
                self.assertIsNotNone(texture.function, texture.where)
                self.assertIn(
                    "SDL_UploadToGPUTexture(",
                    texture.function.body,
                    f"{texture.where} hard-codes a colour format for a "
                    "texture that receives no uploaded pixels",
                )

        # Every texture a render pass draws colour into was created in the
        # renderer format.
        targets = set()
        target_infos = re.finditer(
            r"\(\s*SDL_GPUColorTargetInfo\s*\)\s*\{"
            r"|\bSDL_GPUColorTargetInfo\s+(?P<name>\w+)\s*(?:=\s*\{|=\s*\w+\s*;|;)",
            self.sources.code,
        )
        for match in target_infos:
            function = self.sources.function_at(match.start())
            expressions = []
            if self.sources.code[match.end() - 1] == "{":
                block = self.sources.code[
                    match.end() : _block_end(self.sources.code, match.end() - 1)
                ]
                expressions += re.findall(r"\.texture\s*=\s*([^,}]+)", block)
            if match.group("name") and function:
                scope = self.sources.code[match.end() : function.close_brace]
                expressions += re.findall(
                    rf"\b{match.group('name')}\.texture\s*=\s*([^;]+);", scope
                )
            for expression in expressions:
                targets |= _texture_members_named_in(
                    self.sources, expression, function
                )
        self.assertIn("offscreenTex", targets)
        textures_by_info = {
            (texture.function, texture.name): texture for texture in textures
        }
        for member in sorted(targets):
            creations = list(
                re.finditer(
                    rf"\br->{member}(?:\[[^\]]*\])?\s*=\s*"
                    r"SDL_CreateGPUTexture\(\s*[^,]+,\s*&(\w+)\s*\)",
                    self.sources.code,
                )
            )
            self.assertTrue(creations, f"no creation of render target {member}")
            for creation in creations:
                function = self.sources.function_at(creation.start())
                info = textures_by_info.get((function, creation.group(1)))
                self.assertIsNotNone(info, f"{member}: {creation.group(1)}")
                self.assertEqual(
                    set(info.formats),
                    {COLOR_TARGET_FORMAT},
                    f"render target {member} must use the renderer format",
                )

        self.assertEqual(
            self.renderer.count("SDL_GetGPUSwapchainTextureFormat"),
            1,
            "only the windowed constructor may inspect the swapchain format",
        )

    def test_constructor_selects_windowed_or_fixed_editor_format(self) -> None:
        self.assertRegex(
            self.constructor,
            r"r->colorTargetFormat\s*=\s*window\s*"
            r"\?\s*SDL_GetGPUSwapchainTextureFormat\(device, window\)\s*"
            r":\s*SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM\s*;",
        )
        self.assertIn(
            "SceneRendererGPU *scene_render_gpu_create_windowless",
            self.renderer_header,
        )
        windowless_constructor = self.sources.function_body(
            "SceneRendererGPU *scene_render_gpu_create_windowless"
        )
        self.assertIn(
            "return scene_render_gpu_create(device, NULL);",
            windowless_constructor,
        )

    def test_constructor_fails_for_every_missing_pipeline(self) -> None:
        # The member list comes from the struct, so a new pipeline member is
        # covered without editing this test.
        pipeline_members = self.sources.pipeline_members()
        self.assertGreater(len(pipeline_members), 0)

        # Conditions of the constructor's `if` statements that end the
        # construction (goto fail or return NULL).
        constructor = self.sources.function("SceneRendererGPU *scene_render_gpu_create(")
        code = self.sources.code
        failing_conditions = []
        for match in re.finditer(
            r"\bif\s*\(", code[constructor.open_brace : constructor.close_brace]
        ):
            open_paren = constructor.open_brace + match.end() - 1
            close_paren = gpu_renderer_sources.matching_close(code, open_paren, "(", ")")
            after = close_paren + 1
            while code[after].isspace():
                after += 1
            if code[after] == "{":
                statement = code[after : _block_end(code, after)]
            else:
                statement = code[after : code.index(";", after)]
            if re.search(r"\bgoto\s+fail\b|\breturn\s+NULL\b", statement):
                failing_conditions.append(code[open_paren + 1 : close_paren])

        # Either the constructor fails on the member itself, or on a builder
        # function that reports failure and builds the member. A builder
        # covers the members its own body and the top-level tables it names
        # mention. Functions it calls are not followed: a release-all helper
        # names every member without building any.
        checked = set()
        for condition in failing_conditions:
            checked |= {
                member
                for member in pipeline_members
                if re.search(rf"!\s*r->{member}\b", condition)
            }
            for builder in re.findall(r"!\s*(\w+)\s*\(", condition):
                coverage = self._builder_coverage(builder)
                checked |= {
                    member
                    for member in pipeline_members
                    if re.search(rf"\b{member}\b", coverage)
                }
        unchecked = [member for member in pipeline_members if member not in checked]
        self.assertEqual(
            unchecked,
            [],
            f"renderer construction must fail for unchecked pipelines: {unchecked}",
        )

    def _builder_coverage(self, name: str) -> str:
        builders = [
            function for function in self.sources.functions if function.name == name
        ]
        # Initialized top-level data only; a struct definition names every
        # member without building any.
        tables = {
            block.name: gpu_renderer_sources.mask_code(block.text)
            for block in self.sources.blocks
            if block.name and block.header.rstrip().endswith("=")
        }
        texts = []
        for builder in builders:
            body = gpu_renderer_sources.mask_code(builder.body)
            texts.append(body)
            texts += [
                tables[identifier]
                for identifier in set(re.findall(r"\b\w+\b", body))
                if identifier in tables
            ]
        return "\n".join(texts)

    def test_backend_parity_covers_both_construction_modes(self) -> None:
        self.assertIn(
            "pWindowed = scene_render_gpu_create(pDevice, pWindow);",
            self.parity,
        )
        self.assertIn(
            "pWindowless = scene_render_gpu_create_windowless(pDevice);",
            self.parity,
        )
        self.assertIn("if (!pWindowed)", self.parity)
        self.assertIn("if (!pWindowless)", self.parity)
        self.assertIn(
            "F-S1 PASS: all 16 windowed/windowless comparisons passed",
            self.parity,
        )
        self.assertIn("gpu_e1_s2_present_smoke(pWindowed)", self.parity)
        self.assertIn(
            "E1-S2 %s: windowed offscreen scene submitted through late "
            "swapchain presentation",
            self.parity,
        )

        for runner, backend in (
            ("ubuntu-latest", "vulkan"),
            ("windows-latest", "direct3d12"),
            ("macos-15", "metal"),
        ):
            self.assertIn(f"runner: {runner}", self.workflow)
            self.assertIn(f"backend: {backend}", self.workflow)
        self.assertIn("--gpu-parity vulkan", self.workflow)
        self.assertIn("'--gpu-parity', 'direct3d12'", self.workflow)
        self.assertIn("--gpu-parity metal", self.workflow)

    def test_scene_pass_precedes_windowed_swapchain_acquisition(self) -> None:
        self.assertIn("SDL_AcquireGPUCommandBuffer", self.begin_frame)
        self.assertNotIn(
            "ROLLERTryAcquireGPUSwapchainTexture", self.begin_frame
        )
        self.assertEqual(
            self.end_frame.count("ROLLERTryAcquireGPUSwapchainTexture"), 1
        )
        self.assertIn(
            "SDL_GPUTexture *resolveTarget = r->offscreenTex;",
            self.end_frame,
        )
        self.assertNotIn(
            "r->offscreenTex ? r->offscreenTex : r->swapchainTex",
            self.end_frame,
        )

        final_scene_pass = self.end_frame.rfind(
            "SDL_EndGPURenderPass(rp);"
        )
        acquire_swapchain = self.end_frame.index(
            "ROLLERTryAcquireGPUSwapchainTexture"
        )
        present_scene = self.end_frame.index("SDL_BlitGPUTexture")
        submit_frame = self.end_frame.index("SDL_SubmitGPUCommandBuffer(")
        self.assertLess(final_scene_pass, acquire_swapchain)
        self.assertLess(acquire_swapchain, present_scene)
        self.assertLess(present_scene, submit_frame)

    def test_windowless_path_downloads_before_fenced_submission(self) -> None:
        readback_branch = self.end_frame.index("if (bReadback) {")
        download_scene = self.end_frame.index("SDL_DownloadFromGPUTexture")
        acquire_swapchain = self.end_frame.index(
            "ROLLERTryAcquireGPUSwapchainTexture"
        )
        fenced_submit = self.end_frame.index(
            "SDL_SubmitGPUCommandBufferAndAcquireFence"
        )
        self.assertLess(readback_branch, download_scene)
        self.assertLess(download_scene, acquire_swapchain)
        self.assertLess(acquire_swapchain, fenced_submit)
        self.assertIn("if (!bReadback && r->window)", self.end_frame)

    def test_readback_dimensions_drive_offscreen_allocation(self) -> None:
        self.assertRegex(
            self.renderer_header,
            r"scene_render_gpu_end_frame_readback\s*\("
            r"[\s\S]*?Uint32 uiWidth,\s*Uint32 uiHeight\s*\);",
        )
        dimension_selection = self.end_frame.split(
            "bool bReadback = pbyPixels != NULL;", 1
        )[1].split("Uint64 ullPackedSize", 1)[0]
        self.assertRegex(
            dimension_selection,
            r"if \(bReadback\) \{[\s\S]*?"
            r"renderW = \(int\)uiReadbackWidth;[\s\S]*?"
            r"renderH = \(int\)uiReadbackHeight;[\s\S]*?"
            r"\} else \{[\s\S]*?r->renderScale",
        )
        self.assertIn(
            "ensure_offscreen_texture(r, renderW, renderH);",
            self.end_frame,
        )

    def test_offscreen_texture_reallocates_when_dimensions_change(self) -> None:
        self.assertIn(
            "r->offscreenW == w && r->offscreenH == h",
            self.ensure_offscreen,
        )
        self.assertIn(
            "SDL_ReleaseGPUTexture(r->device, r->offscreenTex)",
            self.ensure_offscreen,
        )
        self.assertIn("r->offscreenW   = w;", self.ensure_offscreen)
        self.assertIn("r->offscreenH   = h;", self.ensure_offscreen)
        self.assertIn(
            "E1-S3 PASS: caller-sized offscreen resize matrix completed at "
            "320x200 and 853x480 independent of renderScale=2.0/0.5",
            self.parity,
        )
        self.assertIn(
            "scene_render_gpu_set_render_scale(pWindowed, 2.0f)",
            self.parity,
        )
        self.assertIn(
            "scene_render_gpu_set_render_scale(pWindowless, 0.5f)",
            self.parity,
        )

    def _assert_every_projection_uses_effective_screen_scale(self) -> None:
        # A projection path is any fovX/fovY computed from the camera's
        # fovScale. Its screen scale `ss` must come from
        # scene_gpu_effective_screen_scale(r, vpH), directly or through a
        # parameter that every caller fills with it.
        code = self.sources.code
        paths = set()
        for match in re.finditer(r"\bfov([XY])\s*=\s*([^;]*\bfovScale\b[^;]*);", code):
            axis, value = match.group(1), match.group(2)
            function = self.sources.function_at(match.start())
            self.assertIsNotNone(function, f"fov{axis} at file scope")
            where = f"fov{axis} in {function.name}"
            self.assertRegex(value, r"\bss\b", f"{where} must scale by ss")
            before = code[function.open_brace : match.start()]
            assignments = re.findall(r"\bss\s*=(?!=)\s*([^;]+);", before)
            self.assertTrue(assignments, f"{where}: ss is not assigned")
            scale = assignments[-1].strip()
            if scale.startswith("scene_gpu_effective_screen_scale("):
                self.assertEqual(scale, "scene_gpu_effective_screen_scale(r, vpH)", where)
                if axis == "Y":
                    self.assertRegex(value, r"/\s*\(float\)\s*vpH\b", where)
            else:
                self.assertRegex(
                    function.header,
                    rf"\b{re.escape(scale)}\s*[,)]",
                    f"{where}: ss = {scale} is neither "
                    "scene_gpu_effective_screen_scale(r, vpH) nor a parameter",
                )
                calls = self.sources.calls(function.name)
                self.assertTrue(calls, f"{where}: {function.name} is never called")
                for arguments in calls:
                    self.assertIn(
                        "scene_gpu_effective_screen_scale(r, vpH)",
                        arguments,
                        f"{function.name}({arguments})",
                    )
            paths.add(function.name)
        # Four paths today: build_mvp (through scene_render_gpu_build_vp),
        # scene_render_gpu_project_to_ndc, scene_render_gpu_quad_frustum_culled
        # and the label and pick projection in
        # scene_gpu_debug_quad. The floor keeps the scan from
        # passing when it matches nothing; lower it only when paths are merged.
        self.assertGreaterEqual(len(paths), 4, sorted(paths))

    def test_editor_viewport_preserves_legacy_projection(self) -> None:
        self.assertIn(
            "int projectionReferenceHeight;", self.renderer_struct
        )
        self.assertIn(
            "screenScale *= (float)viewportHeight\n"
            "                     / (float)r->projectionReferenceHeight;",
            self.renderer,
        )
        self._assert_every_projection_uses_effective_screen_scale()
        self.assertIn(
            "game_render_set_projection_reference_height(\n"
            "        g_pGameRenderer, YMAX > 0 ? YMAX : 200);",
            self.editor_scene,
        )

        legacy_focal_length = 270.0
        for reference_height, base_screen_scale in (
            (200.0, 1.0),
            (400.0, 2.0),
        ):
            expected_fov_y = (
                2.0
                * legacy_focal_length
                * base_screen_scale
                / reference_height
            )
            expected_horizon_fraction = (
                base_screen_scale
                * (199.0 - 115.0)
                / reference_height
            )
            for viewport_height in (200.0, 480.0, 800.0, 1440.0):
                screen_scale = (
                    base_screen_scale
                    * viewport_height
                    / reference_height
                )
                actual_fov_y = (
                    2.0
                    * legacy_focal_length
                    * screen_scale
                    / viewport_height
                )
                actual_horizon_fraction = (
                    screen_scale * (199.0 - 115.0) / viewport_height
                )
                self.assertAlmostEqual(actual_fov_y, expected_fov_y)
                self.assertAlmostEqual(
                    actual_horizon_fraction, expected_horizon_fraction
                )


if __name__ == "__main__":
    unittest.main()
