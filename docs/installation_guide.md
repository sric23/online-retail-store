# Part B: Installation & Deployment Guide

## 1. Prerequisites

- **Operating System:** Ubuntu Linux (22.04 LTS or newer)
- **System Packages:** `apache2`, `mysql-server`, `libmysqlclient-dev`, `libssl-dev`, `gcc`, `make`

## 2. Step-by-Step Setup

### 1. Install Dependencies & Enable Apache CGI:

```bash
sudo apt update
sudo apt install -y apache2 mysql-server libmysqlclient-dev libssl-dev gcc make
sudo a2enmod cgid
sudo systemctl restart apache2
```

### 2. Initialize MySQL Database & Service User:

```bash
sudo mysql < schema.sql
sudo mysql -e "CREATE USER IF NOT EXISTS 'retail_user'@'localhost' IDENTIFIED BY 'retail_pass'; GRANT ALL PRIVILEGES ON retail_db.* TO 'retail_user'@'localhost'; FLUSH PRIVILEGES;"
```

### 3. Compile C Binaries & Deploy Web Assets:

```bash
gcc -Wall -Wextra store_daemon.c -o store_daemon \$(mysql_config --cflags --libs) -lssl -lcrypto -lpthread
sudo gcc -Wall -Wextra store.cgi.c -o /usr/lib/cgi-bin/store.cgi
sudo chmod 755 /usr/lib/cgi-bin/store.cgi
sudo cp index.html /var/www/html/index.html
```

### 4. Start the Backend Daemon:

```bash
./store_daemon
```

### 5. Access the Application:

Open <http://localhost/> in any web browser.
