# HDRI 环境贴图说明

- `monument_twilight.hdr`：由 VIPTERRA 内部程序化资产生成器 `MonumentHdriGen` 原创合成的 1024×512 Radiance RGBE 晨昏青金静谧海天 HDR 环境图（含柔和云辉与太阳光源，CC0 自研原创资产）。
- 本引擎同时完全支持加载来自 [Poly Haven](https://polyhaven.com/hdris) 的外部 CC0 `.hdr` 环境贴图（直接修改场景中 `EnvironmentComponent::hdriPath` 即可）。
