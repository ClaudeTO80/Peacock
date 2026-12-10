# Evaluation: a `Crypto` module in TK4CPP

Status: evaluation only. No change has been made to TK4CPP. Date: 10 December 2026.

## 1. Current situation

- `Crypto` is already listed in `TK4CPP_KNOWN_MODULES` in TK4CPP's root `CMakeLists.txt`, but the directory `modules/Crypto` **does not exist**. It is a placeholder: it is not configured or built.
- The use of OpenSSL is currently limited to the `JWT` module (`modules/JWT/src/JWTHandler.cpp`, `ConstantTime.h`):
  - `EVP_MAC` (HMAC-SHA256) for the HS256 signature;
  - `RAND_bytes` to generate keys;
  - `EVP_KDF` (HKDF, RFC 5869) to derive sub-keys;
  - `OPENSSL_cleanse` to wipe keys;
  - `CRYPTO_memcmp` for constant-time comparison of signatures;
  - `mlock` and `MADV_DONTDUMP` for the pages that hold the key (implemented in JWT, not in OpenSSL).
- Peacock will use OpenSSL in three places: the agent's TLS (through httplib, already active), SHA-256 hashes of file chunks and of the manifest (design, section 5), and JWT tokens (already in the JWT module).

## 2. What Peacock needs

| Need | Where | Primitive |
|---|---|---|
| Hash of 5 MB chunks and of the whole file | file transfer (section 5) | SHA-256, also in streaming mode |
| Token or identifier generation | `attemptId`, secrets | `RAND_bytes` |
| Comparison of signatures or digests | chunk verification | constant-time comparison |
| Wiping of secrets | JWT, loaded certificates | cleanse |
| Signing and verifying tokens | JWT | HMAC-SHA256 (already in JWT) |

TLS is not part of this module: httplib already manages the OpenSSL context. Moving it into TK4CPP would add an abstraction with no benefit for now.

## 3. Options

**A. A `TK4CPP::Crypto` module with shared primitives (recommended).**
Exposes SHA-256 (one-shot and streaming), HMAC, HKDF, `random_bytes`, `constant_time_equal`, and `secure_wipe`. JWT stays unchanged until the Crypto module is verified; then it can delegate its primitives to it.

**B. Each module uses OpenSSL directly.**
Simpler today, but it duplicates the wipe, comparison, and hash logic in Peacock and in future modules. The security rules (for example `CRYPTO_memcmp`) risk drifting apart.

**C. A local wrapper in Peacock.**
Avoids touching TK4CPP, but the primitives stay outside the framework that should host them.

## 4. Proposed API (option A)

Namespace `TK4CPP::Crypto`, public headers in `include/TK4CPP/Crypto/`, and no OpenSSL types in public headers (convention in TK4CPP's `CLAUDE.md`).

```cpp
namespace TK4CPP::Crypto {
    enum class ErrorCode { OpenSslFailure, InvalidLength };
    struct Error { ErrorCode code; std::string message; };
    template <class T> using Result = std::expected<T, Error>;

    using Digest = std::array<std::uint8_t, 32>;

    Result<Digest> sha256(std::span<const std::byte> data);

    class Sha256Stream {            // streaming, for files of several GB
    public:
        Result<void> update(std::span<const std::byte> data);
        Result<Digest> finish();
    };

    Result<std::vector<std::byte>> randomBytes(std::size_t n);
    Result<Digest> hmacSha256(std::span<const std::byte> key, std::span<const std::byte> data);
    bool constantTimeEqual(std::span<const std::byte> a, std::span<const std::byte> b) noexcept;
    void secureWipe(std::span<std::byte> data) noexcept;
}
```

The API uses `std::span` and `std::array`, so it does not expose `EVP_*` types.

## 5. Risks and points to verify

- **OpenSSL 3.x.** The functions used (`EVP_MAC`, `EVP_KDF`) require OpenSSL 3.0 or later. JWT already requires this, so it is not a new constraint.
- **Export macro.** Every public symbol needs `TK4CPP_CRYPTO_EXPORT`; otherwise the shared build fails only at link time on Linux.
- **Verification.** Tests with NIST vectors for SHA-256 and RFC 4231 for HMAC; RFC 5869 for HKDF (already used in JWT); timing tests for the comparison, as in JWT (`TK4CPP_JWT_TIMING=1`).
- **Not verified:** Windows, macOS, Clang, and any OpenSSL version other than 3.0.13.
- **Temporary duplication.** Until JWT delegates, the primitives exist in two places. This must be tracked.

## 6. Proposed plan

1. Confirm option A.
2. In TK4CPP, on a dedicated branch: create `modules/Crypto` with `SHA-256`, `randomBytes`, `constantTimeEqual`, and `secureWipe`; tests with NIST vectors; shared and static builds.
3. Only after that: make JWT delegate to the Crypto module and rerun the JWT tests (46/46 as root, 48/48 as an unprivileged user, timing 2/2, ASan 45/45).
4. In Peacock: use `Crypto::Sha256Stream` for the chunks, removing the direct OpenSSL dependency for hashing.

## 7. Decision required

Do you confirm option A, and that the work in TK4CPP is done on a dedicated branch? I will not modify TK4CPP without your confirmation.
