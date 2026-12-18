# 提取、提交与测试事务规则

## 事务边界

每个可交付批次是独立事务：审计 → 设计 → 实现 → clean build → tests → CI → 复核 → 结果。批次提交进入隔离分支，不直接修改默认分支。

## 源仓库保护

- jefferyliangmh/lsm-tree 只读。
- 禁止在源仓库创建/移动分支、commit、push、PR 或修改内容。
- 只提取通用机制；领域逻辑留在源项目。
- 源码/第三方代码只有逐文件确认许可证后才能复制，否则独立重写并记录行为来源。

## Git 事务

- 每个批次固定 source SHA、infra base SHA 和工作分支。
- 一个批次的逻辑变更形成可审查 commit；未经测试不得推 main。
- 更新 ref 使用 expected SHA；出现并发变化时先重新读取，不盲覆盖。
- 失败批次保留日志和原因；修复后创建新 commit，不能把旧 CI 结果当成新 SHA 的证明。
- 未经明确授权不合并 main。

## 构建事务

每个配置均从干净目录开始：删除旧 build → 重新配置并验证 C++23 → 全量构建 → 全量 CTest → install → 独立 consumer find_package、链接和运行。ASan/UBSan 与 TSan 使用不同干净目录。

## 测试证据

CI 必须对应本批最终 commit SHA。失败须分类：产品缺陷、测试夹具、环境故障、超时或证据不足。不得删测试、降低断言、跳过错误或缩小场景制造 PASS。TSan 不是内存回收协议证明；进程 crash 不等于掉电持久性证明。未跑的平台和场景明确标注未验证。

## 本批验收条件

GCC/Clang/MSVC C++23 构建与测试、ASan/UBSan、TSan、安装包独立 consumer、契约/实现一致、源仓库无写操作。PR 评审和合并另行执行，不自动合并。
