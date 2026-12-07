# models/

本目录只放说明，不提交模型文件（`.onnx`、`.pt`、`.engine` 等都被 `.gitignore` 排除）。

每个模型目录的布局：

```
models/<模型名>/
  model.onnx      # 导出的模型，opset >= 17
  model.json      # 元数据，格式见 python/oi_tools/model_meta.py
```

模型权重的许可证必须登记在 `third_party/dependencies.json` 并通过 `tools/check_licenses.py`。
