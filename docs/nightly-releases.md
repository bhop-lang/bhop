# Nightly Releases

The [`.github/workflows/nightly.yml`](../.github/workflows/nightly.yml) workflow builds, tests, signs, and publishes daily builds of the verified 3-stage self-hosted `bhopc` compiler and a deterministic source snapshot to the dedicated `bhop-lang/nightlies` repository.

Keeping nightly releases in `bhop-lang/nightlies` leaves `bhop-lang/bhop` free of nightly tags and release clutter while still providing direct, unauthenticated HTTPS downloads and GitHub-hosted CDN bandwidth.

## What Is Published

Each nightly release is tagged `nightly-YYYY-MM-DD` (UTC) in `bhop-lang/nightlies` and retains the last **30** nightlies. Assets use stable filenames so both pinned and `latest` URLs work:

- `bhopc-macos-arm64.tar.gz` — macOS ARM64 (`macos-latest`), Developer ID signed and Apple notarized
- `bhopc-linux-x86_64.tar.gz` — Linux x86-64 (`ubuntu-24.04`)
- `bhopc-linux-arm64.tar.gz` — Linux ARM64 (`ubuntu-24.04-arm`)
- `bhop-src.tar.gz` — deterministic `git archive` source snapshot of `bhop-lang/bhop`
- `SHA256SUMS.txt` — SHA-256 checksums for all four tarballs
- `SHA256SUMS.txt.minisig` — Minisign signature over `SHA256SUMS.txt`
- `manifest.json` — machine-readable metadata (`tag`, `version`, `commit`, `files`)

Always-latest download URLs:

```sh
curl -fsSLO https://github.com/bhop-lang/nightlies/releases/latest/download/bhopc-macos-arm64.tar.gz
curl -fsSLO https://github.com/bhop-lang/nightlies/releases/latest/download/bhopc-linux-x86_64.tar.gz
curl -fsSLO https://github.com/bhop-lang/nightlies/releases/latest/download/bhopc-linux-arm64.tar.gz
curl -fsSLO https://github.com/bhop-lang/nightlies/releases/latest/download/bhop-src.tar.gz
curl -fsSLO https://github.com/bhop-lang/nightlies/releases/latest/download/SHA256SUMS.txt
curl -fsSLO https://github.com/bhop-lang/nightlies/releases/latest/download/SHA256SUMS.txt.minisig
```

## One-Time Setup

### 1. Create the `bhop-lang/nightlies` repository

Create a public repository named `bhop-lang/nightlies` initialized with a `main` branch and a `README.md` (include your Minisign public key and the verification commands below).

### 2. Create the `nightly-release` GitHub Environment

In **`bhop-lang/bhop` → Settings → Environments**:

1. Create an environment named `nightly-release`.
2. Under **Deployment branches and tags**, select **Selected branches and tags** and add a rule for `main` only. This ensures pull requests and feature branches can never access signing or publishing secrets.

All secrets below go into the `nightly-release` environment.

### 3. Cross-repo publishing token (`NIGHTLIES_REPO_TOKEN`)

Create a **Fine-grained Personal Access Token** (or a GitHub App installation token):

- **Resource owner**: `bhop-lang`
- **Repository access**: Only select repositories → `bhop-lang/nightlies`
- **Repository permissions**: `Contents: Read and write`

Save the token as the environment secret `NIGHTLIES_REPO_TOKEN`.

### 4. Minisign signing key

Generate a dedicated Ed25519 keypair locally:

```sh
minisign -G -p bhop-nightly-public.key -s bhop-nightly.key
```

Add these environment secrets in `nightly-release`:

| Secret | Value |
|---|---|
| `MINISIGN_PRIVATE_KEY` | Full contents of `bhop-nightly.key` |
| `MINISIGN_PASSWORD` | Passphrase chosen when generating the key (leave unset if generated with `-W`) |
| `MINISIGN_PUBLIC_KEY` | The single base64 public key line (line 2 of `bhop-nightly-public.key`, starting with `RW...`), used for CI self-verification |

Publish the `RW...` public key string in `bhop-lang/nightlies`'s `README.md`, and keep an offline backup of `bhop-nightly.key`.

### 5. Apple Developer signing and notarization (macOS)

Requires an active Apple Developer Program membership.

#### a) Export Developer ID Application certificate (`.p12`)

1. In the Apple Developer portal (**Certificates, Identifiers & Profiles → Certificates**), create a **Developer ID Application** certificate (not "Apple Development") and download it.
2. Double-click the `.cer` file to add it to Keychain Access on your Mac.
3. Confirm the exact signing identity name:
   ```sh
   security find-identity -v -p codesigning
   ```
   Copy the quoted string, e.g. `Developer ID Application: Your Name (TEAMID)`.
4. In Keychain Access (**My Certificates**), right-click the `Developer ID Application` certificate → **Export…** → save as `developer-id.p12` with a strong export password.
5. Base64-encode the `.p12` file without line wrapping:
   ```sh
   base64 -i developer-id.p12 | tr -d '\n' | pbcopy
   ```

#### b) Create an App Store Connect API key (`.p8`)

Using an API key avoids 2FA and password-expiration issues in CI:

1. Open [App Store Connect](https://appstoreconnect.apple.com) → **Users and Access → Integrations → App Store Connect API**.
2. Generate a new key (role: **Developer**), note the **Key ID** and **Issuer ID**, and download the `.p8` file (Apple only allows downloading it once).
3. Base64-encode the `.p8` file:
   ```sh
   base64 -i AuthKey_XXXXXXXXXX.p8 | tr -d '\n' | pbcopy
   ```

#### c) Save Apple secrets in `nightly-release`

| Secret | Value |
|---|---|
| `APPLE_CERT_P12_BASE64` | Base64-encoded `developer-id.p12` |
| `APPLE_CERT_P12_PASSWORD` | Export password for `developer-id.p12` |
| `APPLE_SIGNING_IDENTITY` | Exact identity string, e.g. `Developer ID Application: Your Name (TEAMID)` |
| `APPLE_API_KEY_P8_BASE64` | Base64-encoded `AuthKey_*.p8` |
| `APPLE_API_KEY_ID` | App Store Connect API Key ID |
| `APPLE_API_ISSUER_ID` | App Store Connect API Issuer ID |

## Testing Before Enabling

1. Trigger **Actions → Nightly Release → Run workflow** on `main` with `dry_run: true`. This runs the full 3-stage build, full test suite on all 3 targets, and packages the bundle (skipping any not-yet-configured signing secrets with a warning) without publishing to `bhop-lang/nightlies`.
2. Once all secrets are configured, run again with `dry_run: false` and `force: true` to publish the first nightly and verify:
   - macOS Gatekeeper check on a clean download:
     ```sh
     codesign --verify --strict --verbose=2 bhopc
     spctl --assess -vv --type execute bhopc
     ```
   - Minisign + SHA-256 verification:
     ```sh
     minisign -V -P <PUBLIC_KEY> -m SHA256SUMS.txt
     sha256sum -c --ignore-missing SHA256SUMS.txt
     ```
   - GitHub build provenance attestation (anchored to `bhop-lang/bhop`):
     ```sh
     gh attestation verify bhopc-macos-arm64.tar.gz --repo bhop-lang/bhop
     ```
