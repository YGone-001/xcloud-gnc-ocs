#!/bin/sh
#
# Generate TLS certificates for xCloud OCS
#
# Usage: ./make-certs.sh <output_dir>
# Example: ./make-certs.sh /usr/local/src/xcloud-gnc-ocs/install/etc/xcloud/tls
#
# Domain: 4G EPC (epc.<MCC_MNC>.3gppnetwork.org), matching the OCS
# Diameter identity (ocs.epc.<MCC_MNC>.3gppnetwork.org).
# Override MCC_MNC via environment if needed: MCC_MNC=mnc001.mcc001 ./make-certs.sh <dir>

if [ 1 -ne $# ]; then
    echo "Usage: $0 <output_dir>"
    echo "Example: $0 /usr/local/src/xcloud-gnc-ocs/install/etc/xcloud/tls"
    exit 1
fi

OUTPUT_DIR="$1"
DAYS=3650
MCC_MNC="${MCC_MNC:-mnc002.mcc460}"
EPC_DOMAIN="epc.${MCC_MNC}.3gppnetwork.org"
OCS_FQDN="ocs.${EPC_DOMAIN}"

mkdir -p "$OUTPUT_DIR"

# Clean old CA state
rm -rf demoCA
mkdir demoCA
echo 01 > demoCA/serial
touch demoCA/index.txt

echo "=========================================="
echo " Generating CA certificate"
echo "=========================================="

openssl req -new -x509 -days $DAYS -newkey rsa:2048 -nodes \
    -keyout "$OUTPUT_DIR/ca.key" -out "$OUTPUT_DIR/ca.crt" \
    -subj "/CN=xcloud-ca/C=SY/ST=Damascus/O=xCloud"

echo ""
echo "=========================================="
echo " OCS certificate (${OCS_FQDN})"
echo "=========================================="

openssl genpkey -algorithm rsa -pkeyopt rsa_keygen_bits:2048 \
    -out "$OUTPUT_DIR/ocs.key" 2>/dev/null
openssl req -new -key "$OUTPUT_DIR/ocs.key" \
    -out "$OUTPUT_DIR/ocs.csr" \
    -subj "/CN=${OCS_FQDN}/C=SY/ST=Damascus/O=xCloud" 2>/dev/null
openssl ca -batch -notext -days $DAYS \
    -keyfile "$OUTPUT_DIR/ca.key" -cert "$OUTPUT_DIR/ca.crt" \
    -in "$OUTPUT_DIR/ocs.csr" -out "$OUTPUT_DIR/ocs.crt" \
    -outdir . 2>/dev/null
rm -f "$OUTPUT_DIR/ocs.csr"
chmod 600 "$OUTPUT_DIR/ocs.key"

# Cleanup
rm -rf demoCA
rm -f *.pem

echo ""
echo "=========================================="
echo " Certificates generated in: ${OUTPUT_DIR}"
echo "=========================================="
echo ""
echo " Files:"
ls -la "$OUTPUT_DIR"/*.crt "$OUTPUT_DIR"/*.key 2>/dev/null | \
    awk '{print "  " $NF}'
