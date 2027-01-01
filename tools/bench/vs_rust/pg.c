// Benchmark-only libpq bridge: one synchronous connection per HTTP worker.
#define _POSIX_C_SOURCE 200809L
#include <postgresql/libpq-fe.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

const char *http_date(void) {
    static _Thread_local time_t last;
    static _Thread_local char date[32];
    time_t now = time(NULL);
    if (now != last) {
        struct tm tm;
        gmtime_r(&now, &tm);
        strftime(date, sizeof date, "%a, %d %b %Y %H:%M:%S GMT", &tm);
        last = now;
    }
    return date;
}

static _Thread_local PGconn *db;
static _Thread_local unsigned seed;

static PGresult *checked(PGresult *res, ExecStatusType expected) {
    if (!res || PQresultStatus(res) != expected) {
        fprintf(stderr, "libpq: %s\n", PQerrorMessage(db));
        exit(1);
    }
    return res;
}

static void prepare(const char *name, const char *sql) {
    PQclear(checked(PQprepare(db, name, sql, 0, NULL), PGRES_COMMAND_OK));
}

static void connect_once(void) {
    if (db) return;
    db = PQconnectdb(getenv("POSTGRES_URL"));
    if (PQstatus(db) != CONNECTION_OK) {
        fprintf(stderr, "connect: %s\n", PQerrorMessage(db));
        exit(1);
    }
    prepare("world", "SELECT id,randomnumber FROM world WHERE id=$1 LIMIT 1");
    prepare("fortune", "SELECT id,message FROM fortune");
    prepare("update", "UPDATE world SET randomnumber = new.rnum FROM "
            "(SELECT * FROM UNNEST($1::int[], $2::int[]) AS v(id,rnum) ORDER BY 1) AS new "
            "WHERE world.id = new.id");
}

int32_t pg_random(void) {
    if (!seed) seed = (unsigned)(uintptr_t)&seed ^ (unsigned)getpid();
    return 1 + rand_r(&seed) % 10000;
}

int32_t pg_world(int32_t id) {
    connect_once();
    char key[16];
    snprintf(key, sizeof key, "%d", id);
    const char *args[] = {key};
    PGresult *res = checked(PQexecPrepared(db, "world", 1, args, NULL, NULL, 0), PGRES_TUPLES_OK);
    if (PQntuples(res) != 1 || atoi(PQgetvalue(res, 0, 0)) != id) exit(1);
    int32_t value = atoi(PQgetvalue(res, 0, 1));
    PQclear(res);
    return value;
}

void pg_update(const char *ids, const char *values) {
    const char *args[] = {ids, values};
    PQclear(checked(PQexecPrepared(db, "update", 2, args, NULL, NULL, 0), PGRES_COMMAND_OK));
}

PGresult *pg_fortunes(void) {
    connect_once();
    return checked(PQexecPrepared(db, "fortune", 0, NULL, NULL, NULL, 0), PGRES_TUPLES_OK);
}
