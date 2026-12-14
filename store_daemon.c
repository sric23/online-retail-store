#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/file.h>
#include <mysql/mysql.h>
#include <openssl/evp.h>

#define REQ_FIFO "/tmp/retail_req.fifo"
#define AUDIT_LOG "/tmp/retail_audit.log"
#define SEM_KEY 0x5245544C
#define MAX_REQ 2048
#define MAX_RES 16384

static volatile sig_atomic_t running = 1;
static int req_fd = -1;
static int sem_id = -1;
static MYSQL *conn = NULL;
static pthread_mutex_t db_mutex = PTHREAD_MUTEX_INITIALIZER;

union semun {
    int val;
    struct semid_ds *buf;
    unsigned short *array;
};

void sem_lock(int id) {
    struct sembuf sb = {0, -1, SEM_UNDO};
    while (semop(id, &sb, 1) == -1) {
        if (errno != EINTR) break;
    }
}

void sem_unlock(int id) {
    struct sembuf sb = {0, 1, SEM_UNDO};
    while (semop(id, &sb, 1) == -1) {
        if (errno != EINTR) break;
    }
}

void audit_log(const char *msg) {
    int fd = open(AUDIT_LOG, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return;
    flock(fd, LOCK_EX);
    time_t now = time(NULL);
    struct tm tm_info;
    localtime_r(&now, &tm_info);
    char tbuf[32];
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tm_info);
    char line[1024];
    int len = snprintf(line, sizeof(line), "[%s] %s\n", tbuf, msg);
    if (len > 0) write(fd, line, (size_t)len);
    flock(fd, LOCK_UN);
    close(fd);
}

void sha256_hex(const char *input, char out[65]) {
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int hash_len = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    EVP_DigestUpdate(ctx, input, strlen(input));
    EVP_DigestFinal_ex(ctx, hash, &hash_len);
    EVP_MD_CTX_free(ctx);
    for (unsigned int i = 0; i < hash_len; i++) {
        sprintf(out + (i * 2), "%02x", hash[i]);
    }
    out[64] = '\0';
}

void handle_signal(int sig) {
    (void)sig;
    running = 0;
    if (req_fd != -1) close(req_fd);
}

void *order_worker(void *arg) {
    (void)arg;
    while (running) {
        for (int i = 0; i < 20 && running; i++) sleep(1);
        if (!running) break;

        pthread_mutex_lock(&db_mutex);
        if (conn && mysql_ping(conn) == 0) {
            const char *sql =
                "UPDATE orders SET status = CASE status "
                "WHEN 'Placed' THEN 'Packed' "
                "WHEN 'Packed' THEN 'Shipped' "
                "WHEN 'Shipped' THEN 'Delivered' "
                "ELSE 'Delivered' END "
                "WHERE status <> 'Delivered' "
                "AND TIMESTAMPDIFF(SECOND, created_at, NOW()) >= 20";
            if (mysql_query(conn, sql) == 0) {
                my_ulonglong affected = mysql_affected_rows(conn);
                if (affected > 0) {
                    char logmsg[128];
                    snprintf(logmsg, sizeof(logmsg), "WORKER: Advanced status for %lu active order(s)", affected);
                    audit_log(logmsg);
                }
            }
        }
        pthread_mutex_unlock(&db_mutex);
    }
    return NULL;
}

void process_command(char *cmd_str, char *res, size_t res_size) {
    char *saveptr = NULL;
    char *action = strtok_r(cmd_str, "|", &saveptr);
    if (!action) {
        snprintf(res, res_size, "ERR|Empty command");
        return;
    }

    pthread_mutex_lock(&db_mutex);
    if (!conn || mysql_ping(conn) != 0) {
        snprintf(res, res_size, "ERR|Database connection lost");
        pthread_mutex_unlock(&db_mutex);
        return;
    }

    if (strcmp(action, "LOGIN") == 0) {
        char *user = strtok_r(NULL, "|", &saveptr);
        char *pass = strtok_r(NULL, "|", &saveptr);
        if (!user || !pass) {
            snprintf(res, res_size, "ERR|Missing username or password");
        } else {
            char esc_user[128], hash[65], q[512];
            mysql_real_escape_string(conn, esc_user, user, strlen(user));
            sha256_hex(pass, hash);
            snprintf(q, sizeof(q),
                     "SELECT id, role FROM users WHERE username='%s' AND password_hash='%s'",
                     esc_user, hash);
            if (mysql_query(conn, q) == 0) {
                MYSQL_RES *r = mysql_store_result(conn);
                MYSQL_ROW row = r ? mysql_fetch_row(r) : NULL;
                if (row) {
                    snprintf(res, res_size, "OK|%s|%s", row[1], row[0]);
                    char logmsg[160];
                    snprintf(logmsg, sizeof(logmsg), "AUTH: User '%s' logged in as %s", esc_user, row[1]);
                    audit_log(logmsg);
                } else {
                    snprintf(res, res_size, "ERR|Invalid username or password");
                }
                if (r) mysql_free_result(r);
            } else {
                snprintf(res, res_size, "ERR|%s", mysql_error(conn));
            }
        }
    } else if (strcmp(action, "REG") == 0) {
        char *user = strtok_r(NULL, "|", &saveptr);
        char *pass = strtok_r(NULL, "|", &saveptr);
        if (!user || !pass || strlen(user) < 3 || strlen(pass) < 4) {
            snprintf(res, res_size, "ERR|Username >= 3 chars and password >= 4 chars required");
        } else {
            char esc_user[128], hash[65], q[512];
            mysql_real_escape_string(conn, esc_user, user, strlen(user));
            sha256_hex(pass, hash);
            snprintf(q, sizeof(q),
                     "INSERT INTO users (username, password_hash, role) VALUES ('%s', '%s', 'customer')",
                     esc_user, hash);
            if (mysql_query(conn, q) == 0) {
                snprintf(res, res_size, "OK|Account registered. Please log in.");
                char logmsg[160];
                snprintf(logmsg, sizeof(logmsg), "AUTH: Registered new customer '%s'", esc_user);
                audit_log(logmsg);
            } else {
                snprintf(res, res_size, "ERR|Username already exists");
            }
        }
    } else if (strcmp(action, "LIST_PROD") == 0) {
        if (mysql_query(conn, "SELECT id, name, category, price, stock FROM products ORDER BY id ASC") == 0) {
            MYSQL_RES *r = mysql_store_result(conn);
            MYSQL_ROW row;
            size_t offset = (size_t)snprintf(res, res_size, "OK|");
            int first = 1;
            while (r && (row = mysql_fetch_row(r))) {
                if (offset + 256 >= res_size) break;
                offset += (size_t)snprintf(res + offset, res_size - offset, "%s%s,%s,%s,%s,%s",
                                           first ? "" : ";", row[0], row[1], row[2], row[3], row[4]);
                first = 0;
            }
            if (r) mysql_free_result(r);
        } else {
            snprintf(res, res_size, "ERR|%s", mysql_error(conn));
        }
    } else if (strcmp(action, "ADD_PROD") == 0) {
        char *name = strtok_r(NULL, "|", &saveptr);
        char *cat = strtok_r(NULL, "|", &saveptr);
        char *price_s = strtok_r(NULL, "|", &saveptr);
        char *stock_s = strtok_r(NULL, "|", &saveptr);
        if (!name || !cat || !price_s || !stock_s) {
            snprintf(res, res_size, "ERR|Missing product fields");
        } else {
            sem_lock(sem_id);
            char esc_name[256], esc_cat[128], q[768];
            mysql_real_escape_string(conn, esc_name, name, strlen(name));
            mysql_real_escape_string(conn, esc_cat, cat, strlen(cat));
            double price = atof(price_s);
            int stock = atoi(stock_s);
            snprintf(q, sizeof(q),
                     "INSERT INTO products (name, category, price, stock) VALUES ('%s', '%s', %.2f, %d)",
                     esc_name, esc_cat, price, stock);
            if (mysql_query(conn, q) == 0) {
                snprintf(res, res_size, "OK|Product added");
                char logmsg[512];
                snprintf(logmsg, sizeof(logmsg), "INVENTORY: Added '%s' (Stock: %d, Price: %.2f)", esc_name, stock, price);
                audit_log(logmsg);
            } else {
                snprintf(res, res_size, "ERR|%s", mysql_error(conn));
            }
            sem_unlock(sem_id);
        }
    } else if (strcmp(action, "UPD_PROD") == 0) {
        char *id_s = strtok_r(NULL, "|", &saveptr);
        char *price_s = strtok_r(NULL, "|", &saveptr);
        char *stock_s = strtok_r(NULL, "|", &saveptr);
        if (!id_s || !price_s || !stock_s) {
            snprintf(res, res_size, "ERR|Missing update fields");
        } else {
            sem_lock(sem_id);
            int id = atoi(id_s);
            double price = atof(price_s);
            int stock = atoi(stock_s);
            char q[256];
            snprintf(q, sizeof(q), "UPDATE products SET price=%.2f, stock=%d WHERE id=%d", price, stock, id);
            if (mysql_query(conn, q) == 0) {
                snprintf(res, res_size, "OK|Product updated");
                char logmsg[160];
                snprintf(logmsg, sizeof(logmsg), "INVENTORY: Updated product #%d (Stock: %d, Price: %.2f)", id, stock, price);
                audit_log(logmsg);
            } else {
                snprintf(res, res_size, "ERR|%s", mysql_error(conn));
            }
            sem_unlock(sem_id);
        }
    } else if (strcmp(action, "DEL_PROD") == 0) {
        char *id_s = strtok_r(NULL, "|", &saveptr);
        if (!id_s) {
            snprintf(res, res_size, "ERR|Missing product ID");
        } else {
            sem_lock(sem_id);
            int id = atoi(id_s);
            char q[128];
            snprintf(q, sizeof(q), "DELETE FROM products WHERE id=%d", id);
            if (mysql_query(conn, q) == 0) {
                snprintf(res, res_size, "OK|Product deleted");
                char logmsg[128];
                snprintf(logmsg, sizeof(logmsg), "INVENTORY: Deleted product #%d", id);
                audit_log(logmsg);
            } else {
                snprintf(res, res_size, "ERR|%s", mysql_error(conn));
            }
            sem_unlock(sem_id);
        }
    } else if (strcmp(action, "ORDER") == 0) {
        char *uid_s = strtok_r(NULL, "|", &saveptr);
        char *pid_s = strtok_r(NULL, "|", &saveptr);
        char *qty_s = strtok_r(NULL, "|", &saveptr);
        char *method = strtok_r(NULL, "|", &saveptr);
        if (!uid_s || !pid_s || !qty_s || !method) {
            snprintf(res, res_size, "ERR|Incomplete order details");
        } else {
            int uid = atoi(uid_s);
            int pid = atoi(pid_s);
            int qty = atoi(qty_s);
            char esc_method[64];
            mysql_real_escape_string(conn, esc_method, method, strlen(method));

            sem_lock(sem_id);
            char q[512];
            snprintf(q, sizeof(q), "SELECT price, stock, name FROM products WHERE id=%d", pid);
            if (qty <= 0) {
                snprintf(res, res_size, "ERR|Quantity must be positive");
            } else if (mysql_query(conn, q) == 0) {
                MYSQL_RES *r = mysql_store_result(conn);
                MYSQL_ROW row = r ? mysql_fetch_row(r) : NULL;
                if (!row) {
                    snprintf(res, res_size, "ERR|Product not found");
                } else {
                    double price = atof(row[0]);
                    int stock = atoi(row[1]);
                    char pname[128];
                    snprintf(pname, sizeof(pname), "%s", row[2]);

                    if (stock < qty) {
                        snprintf(res, res_size, "ERR|Insufficient stock (Available: %d)", stock);
                    } else {
                        double total = price * qty;
                        mysql_query(conn, "START TRANSACTION");

                        snprintf(q, sizeof(q), "UPDATE products SET stock = stock - %d WHERE id = %d", qty, pid);
                        int ok1 = (mysql_query(conn, q) == 0);

                        snprintf(q, sizeof(q), "INSERT INTO orders (user_id, total_amount, status) VALUES (%d, %.2f, 'Placed')", uid, total);
                        int ok2 = (mysql_query(conn, q) == 0);
                        my_ulonglong oid = mysql_insert_id(conn);

                        snprintf(q, sizeof(q), "INSERT INTO order_items (order_id, product_id, quantity, unit_price) VALUES (%lu, %d, %d, %.2f)", oid, pid, qty, price);
                        int ok3 = (mysql_query(conn, q) == 0);

                        char txn[64];
                        snprintf(txn, sizeof(txn), "TXN%ld%03d", (long)time(NULL), rand() % 1000);
                        snprintf(q, sizeof(q), "INSERT INTO payments (order_id, transaction_ref, payment_method, status) VALUES (%lu, '%s', '%s', 'Success')", oid, txn, esc_method);
                        int ok4 = (mysql_query(conn, q) == 0);

                        if (ok1 && ok2 && ok3 && ok4) {
                            mysql_query(conn, "COMMIT");
                            snprintf(res, res_size, "OK|%lu|%s|%.2f", oid, txn, total);
                            char logmsg[512];
                            snprintf(logmsg, sizeof(logmsg), "SALE: Order #%lu | User #%d | %dx %s | Total: %.2f | %s (%s)",
                                     oid, uid, qty, pname, total, esc_method, txn);
                            audit_log(logmsg);
                        } else {
                            mysql_query(conn, "ROLLBACK");
                            snprintf(res, res_size, "ERR|Transaction failed");
                        }
                    }
                }
                if (r) mysql_free_result(r);
            } else {
                snprintf(res, res_size, "ERR|%s", mysql_error(conn));
            }
            sem_unlock(sem_id);
        }
    } else if (strcmp(action, "GET_ORDERS") == 0) {
        char *role = strtok_r(NULL, "|", &saveptr);
        char *uid_s = strtok_r(NULL, "|", &saveptr);
        char q[1024];
        if (role && strcmp(role, "admin") == 0) {
            snprintf(q, sizeof(q),
                     "SELECT o.id, u.username, p.name, oi.quantity, o.total_amount, o.status, pay.transaction_ref "
                     "FROM orders o "
                     "JOIN users u ON o.user_id = u.id "
                     "JOIN order_items oi ON oi.order_id = o.id "
                     "JOIN products p ON oi.product_id = p.id "
                     "LEFT JOIN payments pay ON pay.order_id = o.id "
                     "ORDER BY o.id DESC");
        } else {
            int uid = uid_s ? atoi(uid_s) : 0;
            snprintf(q, sizeof(q),
                     "SELECT o.id, u.username, p.name, oi.quantity, o.total_amount, o.status, pay.transaction_ref "
                     "FROM orders o "
                     "JOIN users u ON o.user_id = u.id "
                     "JOIN order_items oi ON oi.order_id = o.id "
                     "JOIN products p ON oi.product_id = p.id "
                     "LEFT JOIN payments pay ON pay.order_id = o.id "
                     "WHERE o.user_id = %d ORDER BY o.id DESC", uid);
        }
        if (mysql_query(conn, q) == 0) {
            MYSQL_RES *r = mysql_store_result(conn);
            MYSQL_ROW row;
            size_t offset = (size_t)snprintf(res, res_size, "OK|");
            int first = 1;
            while (r && (row = mysql_fetch_row(r))) {
                if (offset + 300 >= res_size) break;
                offset += (size_t)snprintf(res + offset, res_size - offset, "%s%s,%s,%s,%s,%s,%s,%s",
                                           first ? "" : ";",
                                           row[0], row[1], row[2], row[3], row[4], row[5], row[6] ? row[6] : "N/A");
                first = 0;
            }
            if (r) mysql_free_result(r);
        } else {
            snprintf(res, res_size, "ERR|%s", mysql_error(conn));
        }
    } else if (strcmp(action, "UPD_ORDER") == 0) {
        char *oid_s = strtok_r(NULL, "|", &saveptr);
        char *status = strtok_r(NULL, "|", &saveptr);
        if (!oid_s || !status) {
            snprintf(res, res_size, "ERR|Missing order ID or status");
        } else {
            int oid = atoi(oid_s);
            char esc_st[32], q[256];
            mysql_real_escape_string(conn, esc_st, status, strlen(status));
            snprintf(q, sizeof(q), "UPDATE orders SET status='%s' WHERE id=%d", esc_st, oid);
            if (mysql_query(conn, q) == 0) {
                snprintf(res, res_size, "OK|Order status updated");
                char logmsg[128];
                snprintf(logmsg, sizeof(logmsg), "ORDER: Admin updated Order #%d to %s", oid, esc_st);
                audit_log(logmsg);
            } else {
                snprintf(res, res_size, "ERR|%s", mysql_error(conn));
            }
        }
    } else if (strcmp(action, "LIST_CUST") == 0) {
        const char *q =
            "SELECT u.id, u.username, COUNT(o.id), IFNULL(SUM(o.total_amount), 0) "
            "FROM users u LEFT JOIN orders o ON u.id = o.user_id "
            "WHERE u.role = 'customer' GROUP BY u.id, u.username ORDER BY u.id ASC";
        if (mysql_query(conn, q) == 0) {
            MYSQL_RES *r = mysql_store_result(conn);
            MYSQL_ROW row;
            size_t offset = (size_t)snprintf(res, res_size, "OK|");
            int first = 1;
            while (r && (row = mysql_fetch_row(r))) {
                if (offset + 200 >= res_size) break;
                offset += (size_t)snprintf(res + offset, res_size - offset, "%s%s,%s,%s,%s",
                                           first ? "" : ";", row[0], row[1], row[2], row[3]);
                first = 0;
            }
            if (r) mysql_free_result(r);
        } else {
            snprintf(res, res_size, "ERR|%s", mysql_error(conn));
        }
    } else if (strcmp(action, "REPORT") == 0) {
        char rev[64] = "0.00", ord_cnt[32] = "0", low_cnt[32] = "0", cust_cnt[32] = "0";
        MYSQL_RES *r;
        MYSQL_ROW row;

        if (mysql_query(conn, "SELECT IFNULL(SUM(total_amount),0), COUNT(*) FROM orders") == 0) {
            r = mysql_store_result(conn);
            if (r && (row = mysql_fetch_row(r))) {
                snprintf(rev, sizeof(rev), "%s", row[0]);
                snprintf(ord_cnt, sizeof(ord_cnt), "%s", row[1]);
            }
            if (r) mysql_free_result(r);
        }
        if (mysql_query(conn, "SELECT COUNT(*) FROM products WHERE stock <= 5") == 0) {
            r = mysql_store_result(conn);
            if (r && (row = mysql_fetch_row(r))) snprintf(low_cnt, sizeof(low_cnt), "%s", row[0]);
            if (r) mysql_free_result(r);
        }
        if (mysql_query(conn, "SELECT COUNT(*) FROM users WHERE role='customer'") == 0) {
            r = mysql_store_result(conn);
            if (r && (row = mysql_fetch_row(r))) snprintf(cust_cnt, sizeof(cust_cnt), "%s", row[0]);
            if (r) mysql_free_result(r);
        }
        snprintf(res, res_size, "OK|%s|%s|%s|%s", rev, ord_cnt, low_cnt, cust_cnt);
    } else {
        snprintf(res, res_size, "ERR|Unknown command");
    }

    pthread_mutex_unlock(&db_mutex);
}

int main(void) {
    srand((unsigned int)time(NULL));
    umask(0);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    sem_id = semget(SEM_KEY, 1, IPC_CREAT | 0666);
    if (sem_id < 0) {
        perror("semget");
        return 1;
    }
    union semun arg;
    arg.val = 1;
    if (semctl(sem_id, 0, SETVAL, arg) < 0) {
        perror("semctl");
        return 1;
    }

    conn = mysql_init(NULL);
    if (!mysql_real_connect(conn, "localhost", "retail_user", "retail_pass", "retail_db", 0, NULL, 0)) {
        fprintf(stderr, "MySQL connection failed: %s\n", mysql_error(conn));
        return 1;
    }

    unlink(REQ_FIFO);
    if (mkfifo(REQ_FIFO, 0666) < 0) {
        perror("mkfifo");
        return 1;
    }

    req_fd = open(REQ_FIFO, O_RDWR);
    if (req_fd < 0) {
        perror("open REQ_FIFO");
        return 1;
    }

    pthread_t worker_tid;
    pthread_create(&worker_tid, NULL, order_worker, NULL);

    audit_log("SYSTEM: store_daemon started (FIFO + SysV Semaphore + pthreads active)");
    printf("store_daemon running. Listening on %s ... (Ctrl+C to stop)\n", REQ_FIFO);

    char line_buf[MAX_REQ];
    size_t line_len = 0;

    while (running) {
        char ch;
        ssize_t n = read(req_fd, &ch, 1);
        if (n <= 0) {
            if (!running) break;
            if (errno == EINTR) continue;
            break;
        }
        if (ch == '\n') {
            line_buf[line_len] = '\0';
            line_len = 0;

            char *sep = strchr(line_buf, '|');
            if (sep) {
                *sep = '\0';
                const char *reply_fifo = line_buf;
                char *cmd = sep + 1;

                char response[MAX_RES];
                process_command(cmd, response, sizeof(response));

                int res_fd = open(reply_fifo, O_WRONLY);
                if (res_fd >= 0) {
                    write(res_fd, response, strlen(response));
                    close(res_fd);
                }
            }
        } else if (line_len < MAX_REQ - 1) {
            line_buf[line_len++] = ch;
        }
    }

    printf("\nShutting down store_daemon cleanly...\n");
    pthread_join(worker_tid, NULL);
    unlink(REQ_FIFO);
    semctl(sem_id, 0, IPC_RMID);
    if (conn) mysql_close(conn);
    audit_log("SYSTEM: store_daemon stopped cleanly");
    return 0;
}
