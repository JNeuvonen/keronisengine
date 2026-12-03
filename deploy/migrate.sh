#!/usr/bin/env bash
# Applies deploy/schema.sql (idempotent baseline) and any unapplied
# deploy/migrations/*.sql files in lexical order, tracking applied files in
# public.schema_migrations.
#
# Usage:
#   DB_CONNECTION_STR="postgresql://..." ./deploy/migrate.sh
#   ./deploy/migrate.sh "postgresql://..."
set -euo pipefail

DB_URL="${1:-${DB_CONNECTION_STR:-}}"
if [[ -z "$DB_URL" ]]; then
    echo "Usage: DB_CONNECTION_STR=... $0  (or pass the libpq URL as \$1)" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

psql "$DB_URL" -v ON_ERROR_STOP=1 -q -f "$SCRIPT_DIR/schema.sql"

psql "$DB_URL" -v ON_ERROR_STOP=1 -q <<'SQL'
CREATE TABLE IF NOT EXISTS schema_migrations (
    filename TEXT PRIMARY KEY,
    applied_at TIMESTAMP WITH TIME ZONE DEFAULT now() NOT NULL
);
SQL

shopt -s nullglob
for file in "$SCRIPT_DIR"/migrations/*.sql; do
    name="$(basename "$file")"
    applied="$(psql "$DB_URL" -v ON_ERROR_STOP=1 -tAc \
        "SELECT 1 FROM schema_migrations WHERE filename = '${name//\'/\'\'}';")"
    if [[ "$applied" == "1" ]]; then
        continue
    fi
    echo "Applying migration: $name"
    psql "$DB_URL" -v ON_ERROR_STOP=1 -1 -q \
        -f "$file" \
        -c "INSERT INTO schema_migrations (filename) VALUES ('${name//\'/\'\'}');"
done

echo "Database schema is up to date."
