#!/usr/bin/env bash
# Generate a local self-signed ECDSA P-256 TLS certificate and private key
# with SAN DNS:localhost,IP:127.0.0.1 for local development and testing.
# Never commit generated private keys to version control.

set -euo pipefail

usage() {
    cat <<'EOF'
Usage: scripts/gen-dev-cert.sh [OUTPUT_DIR] [--days=N] [--help]

Generates a self-signed certificate (cert.pem) and private key (key.pem)
with Subject Alternative Names: DNS:localhost, IP:127.0.0.1.

Arguments:
  OUTPUT_DIR   Directory to write cert.pem and key.pem (default: .dev-certs)
  --days=N     Certificate validity period in days (default: 365)
  --help       Show this help message
EOF
}

OUT_DIR=""
DAYS=365

while [[ "$#" -gt 0 ]]; do
    case "$1" in
        --days=*)
            DAYS="${1#*=}"
            if [[ ! "${DAYS}" =~ ^[1-9][0-9]*$ ]]; then
                echo "Error: --days expects a positive integer, got '${DAYS}'." >&2
                exit 2
            fi
            shift
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        -*)
            echo "Error: unknown option '$1'." >&2
            usage >&2
            exit 2
            ;;
        *)
            if [[ -n "${OUT_DIR}" ]]; then
                echo "Error: unexpected extra argument '$1'." >&2
                usage >&2
                exit 2
            fi
            OUT_DIR="$1"
            shift
            ;;
    esac
done

if [[ -z "${OUT_DIR}" ]]; then
    SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
    REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
    OUT_DIR="${REPO_ROOT}/.dev-certs"
fi

if ! command -v openssl >/dev/null 2>&1; then
    echo "Error: openssl is required but not found in PATH." >&2
    exit 1
fi

mkdir -p "${OUT_DIR}"

CERT_PATH="${OUT_DIR}/cert.pem"
KEY_PATH="${OUT_DIR}/key.pem"

# Restrict default permissions so the private key is never world-readable.
umask 077

OPENSSL_ERR=""
if ! OPENSSL_ERR="$(openssl req -x509 \
    -newkey ec \
    -pkeyopt ec_paramgen_curve:P-256 \
    -nodes \
    -days "${DAYS}" \
    -subj "/CN=localhost" \
    -addext "subjectAltName=DNS:localhost,IP:127.0.0.1" \
    -addext "basicConstraints=critical,CA:FALSE" \
    -addext "keyUsage=critical,digitalSignature" \
    -addext "extendedKeyUsage=serverAuth" \
    -keyout "${KEY_PATH}" \
    -out "${CERT_PATH}" 2>&1 >/dev/null)"; then
    echo "Error: openssl failed to generate dev certificate:" >&2
    echo "${OPENSSL_ERR}" >&2
    rm -f "${KEY_PATH}" "${CERT_PATH}"
    exit 1
fi

chmod 600 "${KEY_PATH}"
chmod 644 "${CERT_PATH}"

echo "Generated self-signed dev certificate:"
echo "  cert: ${CERT_PATH}"
echo "  key:  ${KEY_PATH}"
echo "  SAN:  DNS:localhost, IP:127.0.0.1 (valid ${DAYS} days)"
echo "Note: For local dev/testing only. Do NOT commit private keys."
