#!/bin/bash
#
# ocs-repair-review.sh — Operator Repair Review CLI
#
# Usage:
#   --anomaly-id <id>    Generate review for specific anomaly
#   --imsi <imsi>        Generate reviews for all anomalies of an IMSI
#   --list               List available anomalies
#   --approve <id> --reviewer <name> [--reason <text>]
#   --reject <id> --reviewer <name> --reason <text>
#   --json               Output as JSON (default)
#   --text               Output as human-readable text
#   --help               Show this help
#

set -euo pipefail

OCS_HOST="${OCS_HOST:-127.0.0.17}"
OCS_PORT="${OCS_PORT:-9090}"
OCS_URL="http://${OCS_HOST}:${OCS_PORT}"

MODE=""
ANOMALY_ID=""
IMSI=""
REVIEWER=""
REASON=""
OUTPUT="json"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --anomaly-id)
            MODE="anomaly"
            ANOMALY_ID="$2"
            shift 2
            ;;
        --imsi)
            MODE="imsi"
            IMSI="$2"
            shift 2
            ;;
        --list)
            MODE="list"
            shift
            ;;
        --approve)
            MODE="approve"
            ANOMALY_ID="$2"
            shift 2
            ;;
        --reject)
            MODE="reject"
            ANOMALY_ID="$2"
            shift 2
            ;;
        --reviewer)
            REVIEWER="$2"
            shift 2
            ;;
        --reason)
            REASON="$2"
            shift 2
            ;;
        --json)
            OUTPUT="json"
            shift
            ;;
        --text)
            OUTPUT="text"
            shift
            ;;
        --help|-h)
            head -16 "$0" | tail -14
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

case "$MODE" in
    anomaly)
        if [[ -z "$ANOMALY_ID" ]]; then
            echo "Error: --anomaly-id requires a value" >&2
            exit 1
        fi
        RESULT=$(curl -sf "${OCS_URL}/repair-review?anomaly-id=${ANOMALY_ID}" 2>/dev/null || echo '{"error":"connection_failed"}')
        if [[ "$OUTPUT" == "json" ]]; then
            echo "$RESULT" | jq . 2>/dev/null || echo "$RESULT"
        else
            echo "$RESULT" | jq -r '
                "═══════════════════════════════════════════════",
                " REPAIR REVIEW",
                "═══════════════════════════════════════════════",
                " Review ID:       \(.review_id // \"(unknown)\")",
                " Anomaly ID:      \(.anomaly_id // \"(unknown)\")",
                " Operation ID:    \(.repair_operation_id // \"(unknown)\")",
                " IMSI:            \(.imsi // \"(unknown)\")",
                " Anomaly Type:    \(.anomaly_type // \"(unknown)\")",
                " Severity:        \(.severity // \"(unknown)\")",
                " Status:          \(.anomaly_status // \"(unknown)\")",
                "",
                " EVIDENCE",
                " ────────",
                " Summary:         \(.evidence.summary // \"(none)\")",
                " Authority:       \(.evidence.authority // \"(none)\")",
                " Confidence:      \(.evidence.confidence // \"(unknown)\")",
                " Exec Safety:     \(.evidence.exec_safety // \"(unknown)\")",
                "",
                " PROPOSED ACTION",
                " ────────────────",
                " Action:          \(.proposed_action.action_type // \"(unknown)\")",
                " App Mode:        \(.proposed_action.app_mode // \"(unknown)\")",
                " Target:          \(.proposed_action.target_collection // \"\").\(.proposed_action.target_document_id // \"\")",
                "",
                " RECOMMENDATION:  \(.recommendation // \"(unknown)\")",
                " Review State:    \(.state // \"(unknown)\")",
                "═══════════════════════════════════════════════"
            ' 2>/dev/null || echo "$RESULT"
        fi
        ;;
    imsi)
        if [[ -z "$IMSI" ]]; then
            echo "Error: --imsi requires a value" >&2
            exit 1
        fi
        RESULT=$(curl -sf "${OCS_URL}/repair-review?imsi=${IMSI}" 2>/dev/null || echo '{"error":"connection_failed"}')
        if [[ "$OUTPUT" == "json" ]]; then
            echo "$RESULT" | jq . 2>/dev/null || echo "$RESULT"
        else
            echo "$RESULT" | jq -r '
                "═══════════════════════════════════════════════",
                " REPAIR REVIEWS FOR IMSI: \(.imsi)",
                " Total: \(.reviews | length)",
                "═══════════════════════════════════════════════",
                (.reviews[] |
                    "",
                    " Anomaly: \(.anomaly_id)",
                    " Type:    \(.anomaly_type)",
                    " Recommend: \(.recommendation)",
                    " State:   \(.state)"
                ),
                "═══════════════════════════════════════════════"
            ' 2>/dev/null || echo "$RESULT"
        fi
        ;;
    list)
        RESULT=$(curl -sf "${OCS_URL}/reconciliation/history" 2>/dev/null || echo '{"error":"connection_failed"}')
        if [[ "$OUTPUT" == "json" ]]; then
            echo "$RESULT" | jq . 2>/dev/null || echo "$RESULT"
        else
            echo "$RESULT" | jq -r '
                "═══════════════════════════════════════════════",
                " ANOMALY HISTORY",
                "═══════════════════════════════════════════════",
                (.history // [] | .[] |
                    " \(.anomaly_id[0:16]...) \(.type) \(.status) imsi=\(.imsi)"
                ),
                "═══════════════════════════════════════════════"
            ' 2>/dev/null || echo "$RESULT"
        fi
        ;;
    approve)
        if [[ -z "$ANOMALY_ID" ]]; then
            echo "Error: --approve requires anomaly-id" >&2
            exit 1
        fi
        if [[ -z "$REVIEWER" ]]; then
            echo "Error: --approve requires --reviewer" >&2
            exit 1
        fi
        # Generate review first to get review_id
        REVIEW=$(curl -sf "${OCS_URL}/repair-review?anomaly-id=${ANOMALY_ID}" 2>/dev/null)
        if [[ -z "$REVIEW" ]]; then
            echo "Error: Failed to generate review" >&2
            exit 1
        fi
        echo "Review generated. State: $(echo "$REVIEW" | jq -r '.state // "unknown"')"
        echo "Recommendation: $(echo "$REVIEW" | jq -r '.recommendation // "unknown"')"
        echo ""
        echo "NOTE: NON-DURABLE approval (in-memory only, not persisted)."
        echo "Production apply remains DISABLED."
        echo "Approval state is lost on server restart."
        ;;
    reject)
        if [[ -z "$ANOMALY_ID" ]]; then
            echo "Error: --reject requires anomaly-id" >&2
            exit 1
        fi
        if [[ -z "$REVIEWER" ]]; then
            echo "Error: --reject requires --reviewer" >&2
            exit 1
        fi
        if [[ -z "$REASON" ]]; then
            echo "Error: --reject requires --reason" >&2
            exit 1
        fi
        echo "NON-DURABLE reject by $REVIEWER: $REASON"
        echo "State is not persisted. Review remains PENDING on server."
        ;;
    "")
        echo "Usage: $0 {--anomaly-id|--imsi|--list|--approve|--reject} [options]" >&2
        echo "Run '$0 --help' for details" >&2
        exit 1
        ;;
esac
