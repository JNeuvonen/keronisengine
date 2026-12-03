# Forward SQL Migrations

`deploy/schema.sql` is the idempotent baseline schema containing only the tables required by KeronisEngine.

Add incremental schema changes here as lexically ordered `.sql` files (for example `0001_add_foo.sql`) and apply them with:

```bash
DB_CONNECTION_STR="postgresql://user:pass@localhost:5432/keronis" ./deploy/migrate.sh
```

`migrate.sh` applies `deploy/schema.sql` first, then executes any unapplied `deploy/migrations/*.sql` file inside a transaction and records it in `schema_migrations`.
