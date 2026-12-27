## 变更摘要
- 说明本 PR 解决的问题、涉及的模块（`core` / `editor` / `runtime` / `shaders` / `tests`）与关联审计项/Issue。

## 提交前必检清单（参见 AGENTS.md §5）
- [ ] Windows/Linux/macOS Release 全量目标编译通过（`vipterra_core`、`vipterra_editor_lib`、`vipterra_editor`、`vipterra_runtime`、`vipterra_runtime_dev`、`vipterra_cook`、`vipterra_unit_tests`、`vipterra_integration_tests`、`vipterra_benchmarks`）
- [ ] `ctest --output-on-failure` 100% 通过
- [ ] 架构解耦检查：`vipterra_core`、`vipterra_runtime`、`vipterra_cook` 未链接 `editor/` 或 `Dear ImGui`
- [ ] 如涉及性能敏感路径，已附 `vipterra_benchmarks --repeats 5` 前后对比数据（p50/p95/1% Low/RSS）
- [ ] 如涉及渲染或着色器变更，已核验输出帧截屏与 Vulkan Validation（0 Error）
- [ ] 文档同步检查（`README.md`、`AGENTS.md`、`docs/VIPTERRA使用说明书.md`）
