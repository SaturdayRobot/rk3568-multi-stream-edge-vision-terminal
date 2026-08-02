# Remote Ops Smoke Test Cases

These files are intentionally small operator-test samples for the local lab
console. They are not production artifacts.

## TC-01: Label Package Upload

Purpose: verify the `标签` version channel upload and package list refresh.

File:

- `ppe-labels-smoke-20260801.txt`

Steps:

1. Open `版本通道`.
2. In `标签`, set version `label-smoke-20260801`.
3. Choose `ppe-labels-smoke-20260801.txt`.
4. Click `入库`.
5. Click `同步仓库`.

Expected:

- The label channel shows the uploaded file.
- The package card shows `signed` when the cloud signing key is configured.
- No board service restart should happen.

## TC-02: Model Upload And Safe Failure Path

Purpose: verify model upload, model package selection, command submission, and
failure display without replacing the real model.

File:

- `coco-invalid-magic-smoke-20260801.rknn`

Steps:

1. In `版本通道 -> 模型`, set version `model-smoke-invalid-20260801`.
2. Choose `coco-invalid-magic-smoke-20260801.rknn`.
3. Click `入库`, then `同步仓库`.
4. In `模型下发`, choose model type `COCO / Person`.
5. Select this smoke package and submit with apply mode `restart`.
6. Fill an approval reason such as `smoke test invalid model rejection`.

Expected:

- Upload succeeds and the package appears in the model channel.
- Downlink command reaches the board and fails with a message like
  `model package is not an RKNN file`.
- `rk_video_ai.service` should remain on the existing model after the failure.

## TC-03: Config Validate Payload

Purpose: verify signed command delivery and the board-side INI parser without
changing the board config.

File:

- `config-validate-smoke-20260801.ini`

Command type:

- `config_validate`

Payload:

```json
{
  "content": "<paste config-validate-smoke-20260801.ini content>"
}
```

Expected:

- Command returns `valid=true`.
- No board service restart should happen.

## TC-04: Config Upload Only

Purpose: verify the `配置` version channel upload.

File:

- `config-validate-smoke-20260801.ini`

Steps:

1. In `版本通道 -> 配置`, set version `cfg-smoke-20260801`.
2. Choose `config-validate-smoke-20260801.ini`.
3. Click `入库`, then `同步仓库`.

Expected:

- Upload succeeds and the config package appears in the config channel.
- Do not use this small file for `配置下发`; it is only a parser/upload sample.

## TC-05: App Upload And Safe Failure Package

Purpose: verify app package upload and command failure display with an invalid
application archive.

File:

- `rk3568-app-DO_NOT_DEPLOY-smoke-20260801.tar.gz`

Steps:

1. In `版本通道 -> 应用`, set version `app-smoke-invalid-20260801`.
2. Choose `rk3568-app-DO_NOT_DEPLOY-smoke-20260801.tar.gz`.
3. Click `入库`, then `同步仓库`.

Optional failure-path test:

1. In the app release area, choose this package.
2. Submit `应用升级` with reason `smoke test invalid app rejection`.

Expected:

- Upload succeeds and the app package appears as signed if signing is enabled.
- Optional app upgrade should fail before switching releases because the archive
  is not a valid RK3568 application release.

Do not use this package for production or long-running tests.
