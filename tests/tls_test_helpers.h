#pragma once

#include "httpserver/net/buffer.h"
#include "temp_dir_helper.h"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <cstdio>
#include <string>
#include <string_view>

namespace httpserver::test_util {

// Generates ephemeral self-signed ECDSA P-256 cert, matching key, and a mismatched key
// in a unique temporary directory cleaned up automatically on destruction.
class TempTlsCertFiles {
public:
    TempTlsCertFiles() {
        if (!dir_.valid()) {
            return;
        }
        certPath_ = (dir_.path() / "cert.pem").string();
        keyPath_ = (dir_.path() / "key.pem").string();
        encryptedKeyPath_ = (dir_.path() / "encrypted_key.pem").string();
        otherKeyPath_ = (dir_.path() / "other_key.pem").string();
        valid_ = generateCertAndKey(certPath_, keyPath_, encryptedKeyPath_) &&
                 generateKeyOnly(otherKeyPath_);
    }

    TempTlsCertFiles(const TempTlsCertFiles&) = delete;
    TempTlsCertFiles& operator=(const TempTlsCertFiles&) = delete;

    bool valid() const noexcept { return valid_; }
    const std::string& certPath() const noexcept { return certPath_; }
    const std::string& keyPath() const noexcept { return keyPath_; }
    const std::string& encryptedKeyPath() const noexcept { return encryptedKeyPath_; }
    const std::string& otherKeyPath() const noexcept { return otherKeyPath_; }

private:
    static bool writeKeyPem(const std::string& path, EVP_PKEY* pkey) {
        FILE* f = std::fopen(path.c_str(), "wb");
        if (f == nullptr) {
            return false;
        }
        const int ok = PEM_write_PrivateKey(f, pkey, nullptr, nullptr, 0, nullptr, nullptr);
        std::fclose(f);
        return ok == 1;
    }

    static bool writeEncryptedKeyPem(const std::string& path,
                                     EVP_PKEY* pkey,
                                     std::string_view passphrase) {
        FILE* f = std::fopen(path.c_str(), "wb");
        if (f == nullptr) {
            return false;
        }
        const int ok = PEM_write_PrivateKey(
            f,
            pkey,
            EVP_aes_256_cbc(),
            reinterpret_cast<const unsigned char*>(passphrase.data()),
            static_cast<int>(passphrase.size()),
            nullptr,
            nullptr);
        std::fclose(f);
        return ok == 1;
    }

    static bool generateKeyOnly(const std::string& keyPath) {
        EVP_PKEY* pkey = EVP_EC_gen("P-256");
        if (pkey == nullptr) {
            return false;
        }
        const bool ok = writeKeyPem(keyPath, pkey);
        EVP_PKEY_free(pkey);
        return ok;
    }

    static bool generateCertAndKey(const std::string& certPath,
                                   const std::string& keyPath,
                                   const std::string& encryptedKeyPath) {
        EVP_PKEY* pkey = EVP_EC_gen("P-256");
        if (pkey == nullptr) {
            return false;
        }
        X509* x509 = X509_new();
        if (x509 == nullptr) {
            EVP_PKEY_free(pkey);
            return false;
        }

        bool ok = false;
        if (X509_set_version(x509, 2) == 1 &&
            ASN1_INTEGER_set(X509_get_serialNumber(x509), 1) == 1 &&
            X509_gmtime_adj(X509_getm_notBefore(x509), 0) != nullptr &&
            X509_gmtime_adj(X509_getm_notAfter(x509), 3600L * 24 * 7) != nullptr &&
            X509_set_pubkey(x509, pkey) == 1) {
            X509_NAME* name = X509_get_subject_name(x509);
            X509_NAME_add_entry_by_txt(
                name, "CN", MBSTRING_ASC,
                reinterpret_cast<const unsigned char*>("127.0.0.1"), -1, -1, 0);
            if (X509_set_issuer_name(x509, name) == 1 &&
                X509_sign(x509, pkey, EVP_sha256()) > 0 &&
                writeKeyPem(keyPath, pkey) &&
                writeEncryptedKeyPem(encryptedKeyPath, pkey, "test-passphrase-do-not-prompt")) {
                FILE* cf = std::fopen(certPath.c_str(), "wb");
                if (cf != nullptr) {
                    ok = (PEM_write_X509(cf, x509) == 1);
                    std::fclose(cf);
                }
            }
        }

        X509_free(x509);
        EVP_PKEY_free(pkey);
        return ok;
    }

    TempDir dir_;
    std::string certPath_;
    std::string keyPath_;
    std::string encryptedKeyPath_;
    std::string otherKeyPath_;
    bool valid_ = false;
};

// Socket-free in-process OpenSSL 3 Memory BIO TLS client for deterministic unit tests.
class MemoryBioTlsClient {
public:
    explicit MemoryBioTlsClient(int minVersion = TLS1_2_VERSION, int maxVersion = TLS1_3_VERSION) {
        ctx_ = SSL_CTX_new(TLS_client_method());
        if (ctx_ == nullptr) {
            return;
        }
        SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE, nullptr);
        if (SSL_CTX_set_min_proto_version(ctx_, minVersion) != 1 ||
            SSL_CTX_set_max_proto_version(ctx_, maxVersion) != 1) {
            return;
        }
        ssl_ = SSL_new(ctx_);
        rbio_ = BIO_new(BIO_s_mem());
        wbio_ = BIO_new(BIO_s_mem());
        if (ssl_ == nullptr || rbio_ == nullptr || wbio_ == nullptr) {
            return;
        }
        BIO_set_mem_eof_return(rbio_, -1);
        BIO_set_mem_eof_return(wbio_, -1);
        SSL_set0_rbio(ssl_, rbio_);
        SSL_set0_wbio(ssl_, wbio_);
        SSL_set_connect_state(ssl_);
        valid_ = true;
    }

    ~MemoryBioTlsClient() {
        if (ssl_ != nullptr) {
            SSL_free(ssl_);
        }
        if (ctx_ != nullptr) {
            SSL_CTX_free(ctx_);
        }
    }

    MemoryBioTlsClient(const MemoryBioTlsClient&) = delete;
    MemoryBioTlsClient& operator=(const MemoryBioTlsClient&) = delete;

    bool valid() const noexcept { return valid_; }
    bool isHandshakeComplete() const noexcept { return handshakeDone_; }
    bool receivedCloseNotify() const noexcept { return peerClosed_; }
    int version() const noexcept { return ssl_ != nullptr ? SSL_version(ssl_) : 0; }

    void feedWire(std::string_view bytes) {
        if (bytes.empty()) {
            return;
        }
        (void)BIO_write(rbio_, bytes.data(), static_cast<int>(bytes.size()));
    }

    void setWireEof() {
        (void)BIO_set_mem_eof_return(rbio_, 0);
    }

    std::string drainWire() {
        std::string out;
        char buf[8192];
        while (BIO_ctrl_pending(wbio_) > 0) {
            const int n = BIO_read(wbio_, buf, sizeof(buf));
            if (n <= 0) {
                break;
            }
            out.append(buf, static_cast<std::size_t>(n));
        }
        return out;
    }

    int stepHandshake() {
        if (handshakeDone_) {
            return 1;
        }
        const int r = SSL_do_handshake(ssl_);
        if (r == 1) {
            handshakeDone_ = true;
            return 1;
        }
        return SSL_get_error(ssl_, r);
    }

    bool writePlaintext(std::string_view data) {
        std::size_t off = 0;
        while (off < data.size()) {
            std::size_t written = 0;
            const int r = SSL_write_ex(ssl_, data.data() + off, data.size() - off, &written);
            if (r != 1) {
                return false;
            }
            off += written;
        }
        return true;
    }

    std::string readPlaintext() {
        std::string out;
        char buf[8192];
        for (;;) {
            std::size_t n = 0;
            const int r = SSL_read_ex(ssl_, buf, sizeof(buf), &n);
            if (r == 1) {
                out.append(buf, n);
                continue;
            }
            const int err = SSL_get_error(ssl_, r);
            if (err == SSL_ERROR_ZERO_RETURN) {
                peerClosed_ = true;
            }
            break;
        }
        return out;
    }

    int shutdown() {
        return SSL_shutdown(ssl_);
    }

private:
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
    BIO* rbio_ = nullptr;
    BIO* wbio_ = nullptr;
    bool valid_ = false;
    bool handshakeDone_ = false;
    bool peerClosed_ = false;
};

} // namespace httpserver::test_util
