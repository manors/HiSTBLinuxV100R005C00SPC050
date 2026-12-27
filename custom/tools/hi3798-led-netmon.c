#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GPIO_GREEN "40"
#define GPIO_RED   "41"

static volatile sig_atomic_t running = 1;

static void handle_sig(int sig)
{
	(void)sig;
	running = 0;
}

static void write_sysfs(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	if (fd >= 0) {
		ssize_t n = write(fd, val, strlen(val));
		(void)n;
		close(fd);
	}
}

static void ensure_gpio(const char *num, const char *init_dir)
{
	char path[128];
	snprintf(path, sizeof(path), "/sys/class/gpio/gpio%s/direction", num);
	if (access(path, F_OK) != 0) {
		write_sysfs("/sys/class/gpio/export", num);
		usleep(20000);
	}
	write_sysfs(path, init_dir);
}

static unsigned long long read_net_bytes(void)
{
	FILE *fp = fopen("/proc/net/dev", "r");
	char line[512];
	unsigned long long total = 0;

	if (!fp)
		return 0;

	/* Skip 2 header lines */
	if (!fgets(line, sizeof(line), fp) || !fgets(line, sizeof(line), fp)) {
		fclose(fp);
		return 0;
	}

	while (fgets(line, sizeof(line), fp)) {
		char *colon = strchr(line, ':');
		char *iface = line;
		unsigned long long rx_bytes = 0, tx_bytes = 0;
		unsigned long long d1, d2, d3, d4, d5, d6, d7;

		if (!colon)
			continue;
		*colon = '\0';
		while (*iface == ' ' || *iface == '\t')
			iface++;
		if (strcmp(iface, "lo") == 0)
			continue;

		if (sscanf(colon + 1,
			   "%llu %llu %llu %llu %llu %llu %llu %llu %llu",
			   &rx_bytes, &d1, &d2, &d3, &d4, &d5, &d6, &d7,
			   &tx_bytes) == 9) {
			total += rx_bytes + tx_bytes;
		}
	}

	fclose(fp);
	return total;
}

int main(void)
{
	int fd_red;
	unsigned long long prev_bytes, cur_bytes;

	signal(SIGTERM, handle_sig);
	signal(SIGINT, handle_sig);

	ensure_gpio(GPIO_GREEN, "high");
	ensure_gpio(GPIO_RED, "low");

	fd_red = open("/sys/class/gpio/gpio" GPIO_RED "/value", O_WRONLY);
	if (fd_red < 0)
		return 1;

	prev_bytes = read_net_bytes();

	while (running) {
		cur_bytes = read_net_bytes();
		if (cur_bytes != prev_bytes) {
			prev_bytes = cur_bytes;
			if (write(fd_red, "1", 1) > 0) {
				usleep(45000);
				if (running) {
					ssize_t n = write(fd_red, "0", 1);
					(void)n;
				}
			}
			usleep(55000);
		} else {
			usleep(100000);
		}
	}

	close(fd_red);
	write_sysfs("/sys/class/gpio/gpio" GPIO_GREEN "/value", "0");
	write_sysfs("/sys/class/gpio/gpio" GPIO_RED "/value", "1");
	return 0;
}
