# MGen 项目术语

**MDRC** 专指本项目的 H240 全库邻居验收流程。用户说“给某颗单元跑 MDRC”时，以该单元的 GDS 和 LEF 为待测输入，使用 `reconstruction/tsmc7/run_h240_fixture.sh --full-library`。用户说“给原库单元跑 MDRC”时，待测输入取自原厂库。

判断某颗单元是否跑完 MDRC，要核对该次运行的待测输入、全库覆盖表和最终报告。原库单元出现在邻居列表里，只能说明它被列为邻居。以 MDRC 的运行记录回答验收问题。历史报告中引用的其他测试只供追溯。[运行与结果判读](reconstruction/README.md#h240-正式全库邻居验收)
