#!/usr/bin/env python3
"""Generate the local self-signed certificate used by the SoftAP HTTPS server.

The certificate is intentionally *not* committed: the private key is generated
on the developer machine and ignored by Git. CMake calls this script when
components/link/certs/server.crt or server.key is missing.

Usage:
    python tools/backscreen/gen_https_cert.py [--out-dir components/link/certs]
"""

from __future__ import annotations

import argparse
import datetime as dt
import ipaddress
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

DEFAULT_OUT = Path(__file__).resolve().parents[2] / "components" / "link" / "certs"
VALID_DAYS = 3650


def generate(out_dir: Path) -> tuple[Path, Path]:
    out_dir.mkdir(parents=True, exist_ok=True)
    key = ec.generate_private_key(ec.SECP256R1())
    now = dt.datetime.now(dt.timezone.utc)
    # 设备没有 RTC/SNTP,手机校验的是自己的时间。把起点固定在 2020 年,
    # 避免设备时钟未同步时浏览器把证书判成 "not yet valid"。
    not_before = dt.datetime(2020, 1, 1, tzinfo=dt.timezone.utc)
    subject = issuer = x509.Name(
        [
            x509.NameAttribute(NameOID.COMMON_NAME, "lut.passport"),
            x509.NameAttribute(NameOID.ORGANIZATION_NAME, "Lumen Passport SoftAP"),
        ]
    )
    cert = (
        x509.CertificateBuilder()
        .subject_name(subject)
        .issuer_name(issuer)
        .public_key(key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(not_before)
        .not_valid_after(now + dt.timedelta(days=VALID_DAYS))
        .add_extension(
            x509.SubjectAlternativeName(
                [
                    x509.DNSName("lut.passport"),
                    x509.DNSName("www.lut.passport"),
                    x509.IPAddress(ipaddress.ip_address("192.168.4.1")),
                ]
            ),
            critical=False,
        )
        .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
        .add_extension(
            x509.KeyUsage(
                digital_signature=True,
                content_commitment=False,
                key_encipherment=False,
                data_encipherment=False,
                key_agreement=False,
                key_cert_sign=False,
                crl_sign=False,
                encipher_only=False,
                decipher_only=False,
            ),
            critical=True,
        )
        .add_extension(
            x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH]), critical=False
        )
        .sign(key, hashes.SHA256())
    )

    cert_path = out_dir / "server.crt"
    key_path = out_dir / "server.key"
    cert_path.write_bytes(cert.public_bytes(serialization.Encoding.PEM))
    key_path.write_bytes(
        key.private_bytes(
            encoding=serialization.Encoding.PEM,
            format=serialization.PrivateFormat.TraditionalOpenSSL,
            encryption_algorithm=serialization.NoEncryption(),
        )
    )
    return cert_path, key_path


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_OUT)
    args = parser.parse_args()
    cert, key = generate(args.out_dir)
    print(f"wrote {cert} ({cert.stat().st_size} bytes)")
    print(f"wrote {key} ({key.stat().st_size} bytes, gitignored)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
