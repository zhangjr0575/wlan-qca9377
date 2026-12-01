# Bring-up 记录

每次真机 bring-up 新建 `YYYY-MM-DD-machine.md`，至少包含：

- 笔记本型号、macOS 版本/build、EFI/OpenCore 版本；
- PCI vendor/device/subsystem/revision、ACPI 路径；
- 驱动版本/构建哈希、固件版本/哈希、board 哈希；
- 测试项与结果（引用 `docs/06-验证与风险.md` 的 B1–B20）；
- 关键日志（脱敏）；
- 问题与下一步。

模板：

```markdown
# YYYY-MM-DD Samsung NP800G5M-X06CN

- macOS:
- OpenCore:
- 构建:
- 固件:
- EFI: USB / 内置

## 结果
| ID | 期望 | 实际 | 结果 |
| --- | --- | --- | --- |

## 日志

## 问题
```
