# Nightly Releases

The [`.github/workflows/nightly.yml`](../.github/workflows/nightly.yml) workflow builds, tests, signs, and publishes daily builds of the verified 3-stage self-hosted `bhopc` compiler and a deterministic source snapshot to the dedicated `bhop-lang/nightlies` repository.

Keeping nightly releases in `bhop-lang/nightlies` leaves `bhop-lang/bhop` free of nightly tags and release clutter while still providing direct, unauthenticated HTTPS downloads.

## What Is Published

Each nightly release is tagged `nightly-YYYY-MM-DD` (UTC) in `bhop-lang/nightlies`. The workflow keeps the last **30** nightlies and automatically prunes older ones. Assets use stable filenames so both pinned (`.../releases/download/nightly-YYYY-MM-DD/...`) and always-latest (`.../releases/latest/download/...`) URLs work:

- `bhopc-macos-arm64.tar.gz` — macOS ARM64 (`macos-latest`), Developer ID signed and Apple notarized
- `bhopc-linux-x86_64.tar.gz` — Linux x86-64 (`ubuntu-24.04`)
- `bhopc-linux-arm64.tar.gz` — Linux ARM64 (`ubuntu-24.04-arm`)
- `bhop-src.tar.gz` — deterministic `git archive` source snapshot of `bhop-lang/bhop`
- `SHA256SUMS.txt` — SHA-256 checksums for all four tarballs
- `SHA256SUMS.txt.minisig2` — Minisign 2.0+ signature over `SHA256SUMS.txt`
- `manifest.json` — machine-readable metadata (`tag`, `version`, `commit`, `files`)

---

## One-Time Setup

Follow these steps in order. All GitHub secrets created below belong in the `nightly-release` environment of `bhop-lang/bhop` (**`bhop-lang/bhop` → Settings → Environments → `nightly-release` → Environment secrets → Add environment secret**).

### Step 1: Create the `bhop-lang/nightlies` repository

1. On GitHub, create a new **public** repository named `bhop-lang/nightlies`.
2. Initialize it with a `README.md` so it has a `main` branch (you will paste the public signing key into this `README.md` in Step 7).

### Step 2: Create the `nightly-release` GitHub Environment

1. Open **`bhop-lang/bhop` → Settings → Environments → New environment**.
2. Name it `nightly-release` and click **Configure environment**.
3. Under **Deployment branches and tags**, select **Selected branches and tags**, click **Add deployment branch or tag rule**, enter `main`, and save.

This ensures pull requests and feature branches can never access signing or publishing secrets.

### Step 3: Create and add `NIGHTLIES_REPO_TOKEN`

1. Open **GitHub → your profile menu (top-right) → Settings → Developer settings → Personal access tokens → Fine-grained tokens → Generate new token**.
2. Set:
   - **Token name**: `bhop-nightly-publisher`
   - **Resource owner**: `bhop-lang`
   - **Expiration**: pick a duration and set a calendar reminder to rotate it
   - **Repository access**: **Only select repositories** → select `bhop-lang/nightlies`
   - **Permissions → Repository permissions → Contents**: **Read and write**
3. Click **Generate token** and copy it.
4. Add it as an environment secret in `bhop-lang/bhop` → `nightly-release`:
   - **`NIGHTLIES_REPO_TOKEN`**: the generated token

### Step 4: Generate the Minisign keypair and add Minisign secrets

1. Install Minisign on your Mac (if not already installed):
   ```sh
   brew install minisign
   ```
2. Generate a dedicated Minisign 2.0+ keypair in a temporary directory and enter a strong passphrase when prompted:
   ```sh
   minisign -G -p bhop-nightly-public.key -s bhop-nightly.key
   ```
3. Add these three environment secrets in `bhop-lang/bhop` → `nightly-release`:
   - **`MINISIGN_PRIVATE_KEY`**: copy the full contents of `bhop-nightly.key`:
     ```sh
     pbcopy < bhop-nightly.key
     ```
   - **`MINISIGN_PASSWORD`**: the passphrase you entered in step 4.2.
   - **`MINISIGN_PUBLIC_KEY`**: copy the single base64 public key line (line 2 of `bhop-nightly-public.key`):
     ```sh
     tail -n 1 bhop-nightly-public.key | tr -d '\n' | pbcopy
     ```
4. Save a backup of `bhop-nightly.key` (and its passphrase) in your password manager, keep `bhop-nightly-public.key` handy for Step 7, and delete `bhop-nightly.key` from disk.

### Step 5: Export the Apple Developer ID certificate and add macOS signing secrets

Requires an active Apple Developer Program membership and a Mac.

1. Create a **Developer ID Application** certificate *with its private key in your Mac's login keychain*. Choose one of these two methods:
   - **Method A (easiest, via Xcode):** Open **Xcode → Settings → Accounts**, select your Apple ID and team, click **Manage Certificates…**, click **`+`**, and choose **Developer ID Application**.
   - **Method B (manual, via Keychain Access + Developer Portal):**
     1. Open **Keychain Access → Certificate Assistant → Request a Certificate From a Certificate Authority…**, enter your email, select **Saved to disk**, and save the `.certSigningRequest` file.
     2. In the [Apple Developer Portal](https://developer.apple.com/account/resources/certificates/list), click **`+`**, choose **Developer ID Application**, upload the `.certSigningRequest`, and download the resulting `.cer` file.
     3. Double-click the downloaded `.cer` file to import it into your **login** keychain.
2. Verify the certificate and private key are paired, and find the exact signing identity string:
   ```sh
   security find-identity -v -p codesigning
   ```
   Look for the quoted entry starting with `Developer ID Application:`, for example:
   `Developer ID Application: Your Name (TEAMID)`
3. Add that exact string (without surrounding quotes) as an environment secret in `bhop-lang/bhop` → `nightly-release`:
   - **`APPLE_SIGNING_IDENTITY`**: `Developer ID Application: Your Name (TEAMID)`
4. Export the certificate and private key as a `.p12` file:
   1. Open **Keychain Access**, select the **login** keychain (left sidebar) and **My Certificates** (top tab).
   2. Expand your `Developer ID Application: ...` entry to confirm a private key appears underneath it.
   3. Right-click the `Developer ID Application: ...` certificate → **Export…**.
   4. Set File Format to **Personal Information Exchange (.p12)**, save as `developer-id.p12`, and enter a strong export password (Keychain Access will also prompt for your macOS login password to allow export).
5. Add these two environment secrets in `bhop-lang/bhop` → `nightly-release`:
   - **`APPLE_CERT_P12_PASSWORD`**: the export password you chose in step 5.4.
   - **`APPLE_CERT_P12_BASE64`**: base64-encode `developer-id.p12` with no newlines and paste:
     ```sh
     base64 -i developer-id.p12 | tr -d '\n' | pbcopy
     ```
6. Back up `developer-id.p12` (and its password) in your password manager and delete the local file.

### Step 6: Create an App Store Connect API key and add notarization secrets

Using an App Store Connect API key avoids 2FA prompts and password expirations in CI.

1. Open [App Store Connect](https://appstoreconnect.apple.com) → **Users and Access → Integrations → App Store Connect API** (under the **Team Keys** tab).
2. Copy the **Issuer ID** displayed at the top of the page and add it as an environment secret in `bhop-lang/bhop` → `nightly-release`:
   - **`APPLE_API_ISSUER_ID`**: the Issuer ID UUID
3. Click **`+`** to generate a new key:
   - **Name**: `bhop-nightly-notary`
   - **Access**: **Developer**
4. Click **Download** next to the newly created key to save `AuthKey_<KEY_ID>.p8` (Apple only allows downloading this file once).
5. Add these two environment secrets in `bhop-lang/bhop` → `nightly-release`:
   - **`APPLE_API_KEY_ID`**: the **Key ID** shown in the table for `bhop-nightly-notary`
   - **`APPLE_API_KEY_P8_BASE64`**: base64-encode the `.p8` file with no newlines and paste:
     ```sh
     base64 -i AuthKey_<KEY_ID>.p8 | tr -d '\n' | pbcopy
     ```
6. Back up `AuthKey_<KEY_ID>.p8` in your password manager and delete the local file.

### Step 7: Add the public key and verification instructions to `bhop-lang/nightlies`

Now that you have your `RW...` public key from Step 4 (`tail -n 1 bhop-nightly-public.key`), update `bhop-lang/nightlies`'s `README.md` with that public key and the user download/verification commands from the section below.

### Secrets Checklist (`nightly-release` environment)

Before running a live release, confirm all 10 environment secrets exist in `bhop-lang/bhop` → **Settings → Environments → `nightly-release`**:

| Secret | Source |
|---|---|
| `NIGHTLIES_REPO_TOKEN` | Fine-grained PAT for `bhop-lang/nightlies` (Step 3) |
| `MINISIGN_PRIVATE_KEY` | Contents of `bhop-nightly.key` (Step 4) |
| `MINISIGN_PASSWORD` | Passphrase for `bhop-nightly.key` (Step 4) |
| `MINISIGN_PUBLIC_KEY` | `RW...` public key line (Step 4) |
| `APPLE_SIGNING_IDENTITY` | `Developer ID Application: ...` string (Step 5) |
| `APPLE_CERT_P12_BASE64` | Base64-encoded `developer-id.p12` (Step 5) |
| `APPLE_CERT_P12_PASSWORD` | Export password for `developer-id.p12` (Step 5) |
| `APPLE_API_ISSUER_ID` | App Store Connect Issuer ID (Step 6) |
| `APPLE_API_KEY_ID` | App Store Connect API Key ID (Step 6) |
| `APPLE_API_KEY_P8_BASE64` | Base64-encoded `AuthKey_<KEY_ID>.p8` (Step 6) |

---

## First Run and End-to-End Verification

Once `.github/workflows/nightly.yml` is merged to `main`:

1. **Dry run (optional):** Open **`bhop-lang/bhop` → Actions → Nightly Release → Run workflow** on `main` with `dry_run: true`. This runs the full 3-stage build, full test suite on all 3 targets, and signs/packages the bundle without publishing to `bhop-lang/nightlies`.
2. **Publish first nightly:** Run the workflow again on `main` with `dry_run: false` and `force: true`.
3. **Verify the published release from a clean directory:**

```sh
# Download the macOS binary (or linux-x86_64 / linux-arm64), checksums, and signature
curl -fsSLO https://github.com/bhop-lang/nightlies/releases/latest/download/bhopc-macos-arm64.tar.gz
curl -fsSLO https://github.com/bhop-lang/nightlies/releases/latest/download/SHA256SUMS.txt
curl -fsSLO https://github.com/bhop-lang/nightlies/releases/latest/download/SHA256SUMS.txt.minisig2

# 1. Verify Minisign signature on SHA256SUMS.txt
minisign -V -P <PUBLIC_KEY> -m SHA256SUMS.txt

# 2. Verify SHA-256 checksum
# macOS:
shasum -a 256 -c --ignore-missing SHA256SUMS.txt
# Linux:
# sha256sum -c --ignore-missing SHA256SUMS.txt

# 3. (Optional) Verify GitHub build provenance attestation
gh attestation verify bhopc-macos-arm64.tar.gz --repo bhop-lang/bhop

# 4. Extract and verify macOS Gatekeeper / notarization status (macOS only)
tar -xzf bhopc-macos-arm64.tar.gz
codesign --verify --strict --verbose=2 bhopc-nightly-*-macos-arm64/bin/bhopc
spctl --assess -vv --type execute bhopc-nightly-*-macos-arm64/bin/bhopc
./bhopc-nightly-*-macos-arm64/bin/bhopc --version
```
