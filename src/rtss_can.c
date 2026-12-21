// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause

/*
 * @file rtss_can.c
 * @brief RTSS CAN Daemon - Main Implementation
 *
 * This daemon manages CAN communication between SocketCAN interfaces (VCAN8-VCAN15)
 * and RTSS mailbox. It creates virtual CAN interfaces, listens for CAN frames,
 * converts them to mailbox packets, and communicates with RTSS subsystem.
 *
 * Architecture:
 * SocketCAN Apps → VCAN0-7 → CAN Gateway → VCAN8-15 → RTSS CAN Daemon → RTSS Mailbox
 *
 * Features:
 * - Creates and manages VCAN8-VCAN15 interfaces
 * - Converts SocketCAN frames to RTSS mailbox packets
 * - Comprehensive error recovery and logging
 * - Beginner-friendly code with extensive comments
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <inttypes.h>
#include <sched.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <linux/can.h>
#include <linux/can/raw.h>
#include <sys/select.h>
#include <time.h>
#include <getopt.h>
#include <syslog.h>

#include "rtss_can_config.h"
#include "rtss_can_structures.h"
#include "rtss_can_logging.h"
#include "rtss_can_baud_config.h"
#include "rtss_mb_wrapper.h"
#include <pthread.h>

/* Constants and Configuration */
#define MAX_FRAME_SIZE          sizeof(struct canfd_frame)

/* Retry and timeout configuration */
#define SOCKET_RETRY_COUNT      3
#define SOCKET_RETRY_DELAY_MS   1000
#define RTSS_TIMEOUT_MS         2000
#define INTERFACE_CHECK_INTERVAL_S  5
#define MAX_RECOVERY_ATTEMPTS   5
#define NONBLOCKING_RX_RETRY_DELAY_US 100
#define RX_MAILBOX_ITEMS 10
#define DEVICE_TREE_MODEL_PATH  "/sys/firmware/devicetree/base/model"
#define DEVICE_TREE_MODEL_MAX_LEN 256
#define LEMANS_EVK              "Lemans EVK"
#define LEMANS_EVK_IFP          "Lemans-evk IFP"
#define MONACO_EVK              "Monaco EVK"
#define MONACO_EVK_IFP          "Monaco-evk IFP"

enum board_model {
	BOARD_MODEL_UNKNOWN,
	BOARD_MODEL_LEMANS_EVK,
	BOARD_MODEL_LEMANS_EVK_IFP,
	BOARD_MODEL_MONACO_EVK,
	BOARD_MODEL_MONACO_EVK_IFP,
};

/*
 * @brief CAN Controller State
 *
 * Tracks the state and resources for each CAN controller.
 */
struct can_controller_state {
	int controller_id;                      /* Controller ID (0-7) */
	int vcan_base_index;                    /* VCAN base index for daemon interfaces */
	char vcan_name[16];                     /* VCAN interface name (e.g., "vcan8") */
	int socket_fd;                          /* SocketCAN socket file descriptor */
	int is_enabled;                         /* Controller enabled flag */
	enum can_baud_config current_baud_config;  /* Current baud rate configuration */
	time_t last_error_time;                 /* Last error timestamp */
	int error_count;                        /* Consecutive error count */
	int recovery_attempts;                  /* Number of recovery attempts */
	int use_txfifo;                         /* Use TxFIFO (1) or TxBuffer (0) for TX */
};

struct rx_config {
	int timeout_ms;
	int batch_tx;
	int scheduler_change;
	int rx_cpu;
	int scheduler_policy;
	int scheduler_priority;
	int nice_level;
};

static const struct rx_config rx_defaults = {
	.timeout_ms = -1,
	.scheduler_policy = SCHED_RR,
	.scheduler_priority = 50,
	.nice_level = -10,
};

struct duration_stats {
	uint64_t total_ns;
	uint64_t samples;
	uint64_t max_ns;
};

/* Written only by RX; read by main after joining RX. */
struct rx_stats {
	uint64_t read_calls, read_bytes, read_packets;
	uint64_t timeouts, interrupts, empty_reads, read_errors, malformed_reads;
	uint64_t occupancy_queries, occupancy_errors, max_valid_items;
	int item_size, capacity_items;
	uint64_t invalid_controller, disabled_controller, unavailable_socket;
	uint64_t control_packets, error_packets, unexpected_packets, rx_packets;
	uint64_t conversion_errors, socket_write_errors, socket_partial_writes;
	uint64_t forwarded_packets, socket_send_calls;
	struct duration_stats mailbox_call, read_to_vcan;
};

struct vcan_tx_batch {
	struct canfd_frame frames[RX_MAILBOX_ITEMS];
	struct mmsghdr messages[RX_MAILBOX_ITEMS];
	struct iovec iovecs[RX_MAILBOX_ITEMS];
	unsigned int count;
};

/*
 * @brief Daemon Global State
 *
 * Contains all global state information for the daemon.
 */
struct daemon_state {
	struct can_controller_state controllers[MAX_CAN_CONTROLLERS]; /* Controller states */
	int active_controllers;                /* Number of active controllers */
	int running;                            /* Daemon running flag */
	int debug_mode;                         /* Debug mode flag */
	struct log_config log_config;          /* Logging configuration */
	fd_set read_fds;                       /* File descriptor set for select() */
	int max_fd;                            /* Maximum file descriptor */
	time_t start_time;                     /* Daemon start time */
	int total_frames_processed;            /* Statistics counter */
	int total_errors;                      /* Error counter */
	struct rx_config rx_config;
	struct rx_stats rx_stats;
};

/* Global daemon state */
static struct daemon_state g_daemon_state;

/* Global RTSS mailbox handles - shared by all controllers */
static struct rtss_mb_handle *pTxHandle;
static struct rtss_mb_handle *pRxHandle;

/* RX thread for receiving data from RTSS */
static pthread_t RxThreadHandle;
static atomic_int bRxThreadRunning;
static bool rx_thread_started;
static volatile sig_atomic_t shutdown_requested;
static volatile sig_atomic_t reload_requested;

/* Function prototypes */
static int initialize_daemon(void);
static int setup_can_gateway(void);
static int cleanup_can_gateway(void);
static int create_user_vcan_interfaces(int idx);
static int setup_gateway_rules(void);
static int setup_socket_listener(int controller_id);
static int initialize_rtss_connection(int controller_id);
static int process_incoming_can_frame(int controller_id);
static int convert_socketcan_to_mailbox_packet(const struct canfd_frame *frame,
						struct can_mb_packet *packet,
						int controller_id, ssize_t nbytes);
static int ConvertMailboxPacketToSocketcan(const struct can_mb_packet *pPacket,
					   struct canfd_frame *pFrame,
					   int nControllerId);
static int send_packet_to_rtss(const struct can_mb_packet *packet, int controller_id);
static int configure_can_baudrate(int controller_id, enum can_baud_config baud_config);
static void cleanup_daemon(void);
static void signal_handler(int sig);
static void print_usage(const char *program_name);
static int parse_command_line(int argc, char *argv[]);
static int load_configuration(const char *config_file);
static int select_active_controllers_from_model(void);
static void *RxThreadHandler(void *pArg);
static void log_rx_statistics(void);
static void handle_pending_signals(void);

static uint64_t monotonic_ns(void)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
		return 0;
	return (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
}

static void record_duration(struct duration_stats *stats, uint64_t start, uint64_t end)
{
	uint64_t duration;

	if (!start || !end || end < start)
		return;
	duration = end - start;
	stats->total_ns += duration;
	stats->samples++;
	if (duration > stats->max_ns)
		stats->max_ns = duration;
}

static void configure_rx_thread_scheduler(const struct rx_config *config)
{
	cpu_set_t cpus;
	struct sched_param params = {.sched_priority = config->scheduler_priority};
	int ret;

	if (!config->scheduler_change)
		return;
	CPU_ZERO(&cpus);
	CPU_SET((size_t)config->rx_cpu, &cpus);
	ret = pthread_setaffinity_np(pthread_self(), sizeof(cpus), &cpus);
	if (ret)
		LOG_ERROR_MSG("RX_THREAD", "RX affinity CPU %d failed: %s", config->rx_cpu,
			      strerror(ret));
	else
		LOG_INFO_MSG("RX_THREAD", "RX pinned to CPU %d", config->rx_cpu);
	if (setpriority(PRIO_PROCESS, 0, config->nice_level) != 0)
		LOG_ERROR_MSG("RX_THREAD", "RX nice value %d failed: %s", config->nice_level,
			      strerror(errno));
	else
		LOG_INFO_MSG("RX_THREAD", "RX nice value set to %d", config->nice_level);
	ret = pthread_setschedparam(pthread_self(), config->scheduler_policy, &params);
	if (ret)
		LOG_ERROR_MSG("RX_THREAD", "RX SCHED_RR priority %d failed: %s",
			      config->scheduler_priority, strerror(ret));
	else
		LOG_INFO_MSG("RX_THREAD", "RX SCHED_RR priority set to %d",
			     config->scheduler_priority);
}

static void sample_rx_occupancy(void)
{
	struct rtss_mb_chan_info info;
	struct rx_stats *stats = &g_daemon_state.rx_stats;
	int ret;

	stats->occupancy_queries++;
	ret = rtss_mb_get_chan_stat(pRxHandle, &info);
	if (ret < 0 || info.isz != (int)sizeof(struct can_mb_packet) || info.icnt < 0 ||
	    info.tsz < info.isz) {
		stats->occupancy_errors++;
		if (stats->occupancy_errors == 1)
			LOG_WARN_MSG("RX_STATS", "RX occupancy sample unavailable or invalid");
		return;
	}
	stats->item_size = info.isz;
	stats->capacity_items = info.tsz / info.isz;
	if ((uint64_t)(info.icnt / info.isz) > stats->max_valid_items)
		stats->max_valid_items = (uint64_t)(info.icnt / info.isz);
}

/*
 * @brief Main daemon entry point
 *
 * Initializes the daemon, sets up signal handlers, creates VCAN interfaces,
 * and enters the main event loop to process CAN frames.
 *
 * @param argc Command line argument count
 * @param argv Command line arguments
 * @return Exit status (0 for success, non-zero for error)
 */
int main(int argc, char *argv[])
{
	int ret;
	int i;

	/* Initialize daemon state */
	memset(&g_daemon_state, 0, sizeof(g_daemon_state));
	g_daemon_state.running = 1;
	g_daemon_state.start_time = time(NULL);
	g_daemon_state.rx_config = rx_defaults;
	for (i = 0; i < MAX_CAN_CONTROLLERS; i++)
		g_daemon_state.controllers[i].socket_fd = -1;

	/* Parse command line arguments */
	if (parse_command_line(argc, argv) != 0)
		return EXIT_FAILURE;

	/* Initialize logging system */
	if (log_init(&g_daemon_state.log_config) != 0) {
		fprintf(stderr, "Failed to initialize logging system\n");
		return EXIT_FAILURE;
	}

	LOG_INFO_MSG("DAEMON", "Starting %s daemon", DAEMON_NAME);
	LOG_INFO_MSG("DAEMON", "Daemon Log file path %s ",
		     g_daemon_state.log_config.log_file_path);

	/* Load configuration file for all active controllers */
	if (load_configuration(CONFIG_FILE_PATH) != 0) {
		fprintf(stderr, "Failed to load config file, exiting");
		return EXIT_FAILURE;
	}

	/* Set up signal handlers for graceful shutdown */
	signal(SIGTERM, signal_handler);
	signal(SIGINT, signal_handler);
	signal(SIGHUP, signal_handler);

	/* Initialize daemon components */
	ret = initialize_daemon();
	if (ret != 0) {
		LOG_FATAL_MSG("DAEMON", "Failed to initialize daemon: %d", ret);
		cleanup_daemon();
		return EXIT_FAILURE;
	}

	LOG_INFO_MSG("DAEMON", "Daemon initialized successfully, entering main loop");

	/* Main event loop */
	while (g_daemon_state.running) {
		struct timeval timeout;
		fd_set read_fds_copy;
		int select_ret;

		handle_pending_signals();
		if (!g_daemon_state.running)
			break;

		/* Copy file descriptor set for select() */
		read_fds_copy = g_daemon_state.read_fds;

		/* Set timeout for select() - allows periodic health checks */
		timeout.tv_sec = 1;
		timeout.tv_usec = 0;

		/* Wait for activity on any socket */
		select_ret = select(g_daemon_state.max_fd + 1, &read_fds_copy, NULL, NULL, &timeout);

		if (select_ret < 0) {
			if (errno == EINTR)
				/* Interrupted by signal, continue */
				continue;
			LOG_SYS_ERROR("DAEMON", "select() failed");
			break;
		}

		if (select_ret == 0)
			/* Timeout - continue waiting */
			continue;

		/* Process activity on each controller socket */
		for (i = 0; i < MAX_CAN_CONTROLLERS; i++) {
			struct can_controller_state *ctrl = &g_daemon_state.controllers[i];

			if (ctrl->is_enabled && ctrl->socket_fd >= 0 &&
			    FD_ISSET(ctrl->socket_fd, &read_fds_copy)) {
				/* Process incoming CAN frame */
				ret = process_incoming_can_frame(i);
				if (ret != 0) {
					LOG_ERROR_MSG("CONTROLLER", "Failed to process frame on controller %d: %d", i, ret);
					ctrl->error_count++;
				} else {
					/* Reset error count on successful processing */
					ctrl->error_count = 0;
					g_daemon_state.total_frames_processed++;
				}
			}
		}
	}

	LOG_INFO_MSG("DAEMON", "Shutting down daemon gracefully");
	cleanup_daemon();
	return EXIT_SUCCESS;
}

/*
 * @brief Setup CAN gateway
 *
 * Sets up the complete CAN gateway including user interfaces (VCAN0-7),
 * daemon interfaces (VCAN8-15), and bidirectional gateway rules.
 *
 * @return 0 on success, -1 on error
 */
static int setup_can_gateway(void)
{
	int ret;
	int i;
	int vcan_base_idx = VCAN_BASE_INDEX;
	const char *modules[] = {"can", "can-raw", "can-gw", "vcan"};

	LOG_INFO_MSG("GATEWAY", "Setting up CAN gateway");

	/* Load required kernel modules */
	LOG_INFO_MSG("GATEWAY", "Loading required kernel modules");

	for (i = 0; i < 4; i++) {
		char command[128];

		snprintf(command, sizeof(command), "modprobe %s 2>/dev/null", modules[i]);
		if (system(command) != 0) {
			LOG_WARN_MSG("GATEWAY", "Failed to load module %s (may already be loaded)", modules[i]);
			return -EIO;
		}
	}

	/* Create user VCAN interfaces (VCAN0-N) */
	ret = create_user_vcan_interfaces(0);
	if (ret != 0) {
		LOG_ERROR_MSG("GATEWAY", "Failed to create user VCAN interfaces");
		return ret;
	}

	/* Create daemon VCAN interfaces using vcan_base_index for enabled controllers.
	 * All controllers share the same vcan_base_index.
	 */
	for (i = 0; i < MAX_CAN_CONTROLLERS; i++) {
		if (g_daemon_state.controllers[i].is_enabled) {
			vcan_base_idx = g_daemon_state.controllers[i].vcan_base_index;
			break;
		}
	}
	ret = create_user_vcan_interfaces(vcan_base_idx);
	if (ret != 0) {
		LOG_ERROR_MSG("GATEWAY", "Failed to create daemon VCAN interface");
		return ret;
	}

	/* Setup gateway rules (now both user and daemon vcan nodes exist) */
	ret = setup_gateway_rules();
	if (ret != 0) {
		LOG_ERROR_MSG("GATEWAY", "Failed to setup gateway rules");
		return ret;
	}

	LOG_INFO_MSG("GATEWAY", "CAN gateway setup completed successfully");
	return 0;
}

/*
 * @brief Create user VCAN interfaces (VCAN0-7 or VCAN8-15)
 *
 * Creates the VCAN interfaces for enabled controllers only.
 * For user interfaces (idx=0): creates vcan0-7 based on is_enabled flag
 * For daemon interfaces (idx=8): creates vcan8-15 based on is_enabled flag
 *
 * @param idx Base index (0 for user interfaces, VCAN_BASE_INDEX for daemon interfaces)
 * @return 0 on success, -1 on error
 */
static int create_user_vcan_interfaces(int idx)
{
	char command[256];
	int ret;
	int i;
	int created_count = 0;

	LOG_INFO_MSG("GATEWAY", "Create VCAN interfaces for enabled controllers (base index: %d)",
		     idx);

	for (i = 0; i < MAX_CAN_CONTROLLERS; i++) {
		char interface_name[16];
		int if_index = idx + i;

		/* Skip disabled controllers */
		if (!g_daemon_state.controllers[i].is_enabled) {
			LOG_DEBUG_MSG("GATEWAY", "Skipping, controller %d disabled", i);
			continue;
		}

		snprintf(interface_name, sizeof(interface_name), "vcan%d", if_index);

		/* Check if interface already exists */
		snprintf(command, sizeof(command), "ip link show %s >/dev/null 2>&1", interface_name);
		ret = system(command);

		if (ret == 0) {
			LOG_INFO_MSG("GATEWAY", "Interface %s already exists", interface_name);
		} else {
			/* Create the interface */
			snprintf(command, sizeof(command), "ip link add dev %s type vcan", interface_name);
			ret = system(command);

			if (ret != 0) {
				LOG_ERROR_MSG("GATEWAY", "Failed to create interface %s",
					      interface_name);
				return -EIO;
			}

			LOG_INFO_MSG("GATEWAY", "Created interface %s", interface_name);
		}

		/* Bring the interface up */
		snprintf(command, sizeof(command), "ip link set dev %s up", interface_name);
		ret = system(command);

		if (ret != 0) {
			LOG_ERROR_MSG("GATEWAY", "Failed to bring up interface %s", interface_name);
			return -EIO;
		}

		created_count++;
	}

	LOG_INFO_MSG("GATEWAY", "Created %d VCAN interface(s) at base index %d",
		     created_count, idx);
	return 0;
}

/*
 * @brief Setup gateway rules
 *
 * Sets up bidirectional gateway rules between user interfaces (VCAN0-7)
 * and daemon interfaces (VCAN8-15) for enabled controllers only.
 *
 * @return 0 on success, -1 on error
 */
static int setup_gateway_rules(void)
{
	char command[256];
	int ret;
	int i;
	int rules_created = 0;

	LOG_INFO_MSG("GATEWAY", "Setting up bidirectional gateway rules for enabled controllers");

	/* Clear any existing gateway rules */
	if (system("cangw -F >/dev/null 2>&1") != 0)
		LOG_DEBUG_MSG("GATEWAY", "Best-effort gateway command failed");

	/* Setup bidirectional rules for each enabled controller */
	for (i = 0; i < MAX_CAN_CONTROLLERS; i++) {
		char user_if[16], daemon_if[16];
		struct can_controller_state *ctrl = &g_daemon_state.controllers[i];

		/* Skip disabled controllers */
		if (!ctrl->is_enabled) {
			LOG_DEBUG_MSG("GATEWAY", "Skip gateway rules for disabled controller %d",
				      i);
			continue;
		}

		snprintf(user_if, sizeof(user_if), "vcan%d", i);
		snprintf(daemon_if, sizeof(daemon_if), "vcan%d", ctrl->vcan_base_index + i);

		/* Rule 1: User interface to daemon interface (TX path) */
		snprintf(command, sizeof(command), "cangw -A -s %s -d %s -e -X", user_if, daemon_if);
		ret = system(command);
		if (ret != 0) {
			LOG_ERROR_MSG("GATEWAY", "Failed to add gateway rule: %s -> %s", user_if, daemon_if);
			return ret;
		}

		/* Rule 2: Daemon interface to user interface (RX path) */
		snprintf(command, sizeof(command), "cangw -A -s %s -d %s -e -X", daemon_if, user_if);
		ret = system(command);
		if (ret != 0) {
			LOG_ERROR_MSG("GATEWAY", "Failed to add gateway rule: %s -> %s",
				      daemon_if, user_if);
			return ret;
		}

		LOG_INFO_MSG("GATEWAY", "Setup bidirectional gateway: %s <-> %s (controller %d)",
			     user_if, daemon_if, i);
		rules_created++;
	}

	LOG_INFO_MSG("GATEWAY", "Created %d bidirectional gateway rule(s)", rules_created);
	return 0;
}

/*
 * @brief Cleanup CAN gateway
 *
 * Removes gateway rules and removes VCAN interfaces for enabled controllers only.
 *
 * @return 0 on success, -1 on error
 */
static int cleanup_can_gateway(void)
{
	char command[256];
	int i;
	int cleaned_count = 0;

	LOG_INFO_MSG("GATEWAY", "Cleaning up CAN gateway");

	/* Remove all gateway rules */
	LOG_INFO_MSG("GATEWAY", "Removing gateway rules");
	if (system("cangw -F >/dev/null 2>&1") != 0)
		LOG_DEBUG_MSG("GATEWAY", "Best-effort gateway command failed");

	/* Bring down and remove interfaces for enabled controllers only */
	LOG_INFO_MSG("GATEWAY", "Bringing down VCAN interfaces for enabled controllers");

	for (i = 0; i < MAX_CAN_CONTROLLERS; i++) {
		struct can_controller_state *ctrl = &g_daemon_state.controllers[i];

		/* Skip disabled controllers */
		if (!ctrl->is_enabled) {
			LOG_DEBUG_MSG("GATEWAY", "Skip cleanup for controller %d (disabled)", i);
			continue;
		}

		/* Bring down user interface (vcan0-7) */
		snprintf(command, sizeof(command), "ip link set down vcan%d 2>/dev/null", i);
		if (system(command) != 0)
			LOG_DEBUG_MSG("GATEWAY", "Best-effort gateway command failed");
		snprintf(command, sizeof(command), "ip link delete vcan%d 2>/dev/null", i);
		if (system(command) != 0)
			LOG_DEBUG_MSG("GATEWAY", "Best-effort gateway command failed");

		/* Bring down daemon interface (vcan8-15) */
		snprintf(command, sizeof(command), "ip link set down vcan%d 2>/dev/null",
			 ctrl->vcan_base_index + i);
		if (system(command) != 0)
			LOG_DEBUG_MSG("GATEWAY", "Best-effort gateway command failed");
		snprintf(command, sizeof(command), "ip link delete vcan%d 2>/dev/null",
			 ctrl->vcan_base_index + i);
		if (system(command) != 0)
			LOG_DEBUG_MSG("GATEWAY", "Best-effort gateway command failed");

		LOG_DEBUG_MSG("GATEWAY", "Cleaned up interfaces for controller vcan%d, vcan%d",
			      i, i, ctrl->vcan_base_index + i);
		cleaned_count++;
	}

	LOG_INFO_MSG("GATEWAY", "CAN gateway cleanup completed (%d controller(s) cleaned)",
		     cleaned_count);
	return 0;
}

/*
 * @brief Initialize the daemon
 *
 * Sets up all daemon components including CAN gateway, VCAN interfaces, sockets,
 * and RTSS connections for each enabled controller.
 *
 * @return 0 on success, -1 on error
 */
static int initialize_daemon(void)
{
	int ret;
	int i;
	struct rtss_mb_chan_info info;

	LOG_INFO_MSG("INIT", "Initializing daemon components");

	/* Check if any controllers are active */
	if (g_daemon_state.active_controllers == 0) {
		LOG_FATAL_MSG("INIT", "No active controllers configured (active_controllers=0)");
		LOG_FATAL_MSG("INIT", "Daemon requires at least 1 active controller to start");
		return -ENODEV;
	}

	/* Setup CAN gateway first */
	ret = setup_can_gateway();
	if (ret != 0) {
		LOG_ERROR_MSG("INIT", "Failed to setup CAN gateway");
		return ret;
	}

	/* Initialize file descriptor set */
	FD_ZERO(&g_daemon_state.read_fds);
	g_daemon_state.max_fd = -1;

	/* Open shared RTSS TX mailbox */
	LOG_INFO_MSG("INIT", "Initializing shared RTSS TX mailbox");
	ret = rtss_mb_init_shared_tx(&pTxHandle);
	if (ret != 0) {
		LOG_ERROR_MSG("INIT", "Failed to init shared RTSS TX mailbox: %d", ret);
		return ret;
	}
	LOG_INFO_MSG("INIT", "Shared RTSS TX mailbox init successfully");

	/* Initialize shared RTSS RX mailbox */
	LOG_INFO_MSG("INIT", "Init shared RTSS RX mailbox");
	ret = rtss_mb_init_shared_rx(&pRxHandle);
	if (ret != 0) {
		LOG_ERROR_MSG("INIT", "Failed to init shared RTSS RX mailbox: %d", ret);
		return ret;
	}
	LOG_INFO_MSG("INIT", "Shared RTSS RX mailbox init successfully");

	ret = rtss_mb_get_chan_stat(pRxHandle, &info);
	if (ret < 0) {
		LOG_ERROR_MSG("INIT", "Failed to inspect RX channel: %d", ret);
		return ret;
	}
	if (info.isz != (int)sizeof(struct can_mb_packet)) {
		LOG_ERROR_MSG("INIT", "RX item size %d does not match CAN packet size %zu",
			      info.isz, sizeof(struct can_mb_packet));
		return -EPROTO;
	}

	/* Initialize each CAN controller */
	for (i = 0; i < MAX_CAN_CONTROLLERS; i++) {
		struct can_controller_state *ctrl = &g_daemon_state.controllers[i];

		if (!ctrl->is_enabled) {
			LOG_INFO_MSG("INIT", "Controller %d disabled, skipping", i);
			continue;
		}
		ctrl->controller_id = i;
		snprintf(ctrl->vcan_name, sizeof(ctrl->vcan_name), "vcan%d",
			 ctrl->vcan_base_index + i);
		ctrl->socket_fd = -1;
		ctrl->error_count = 0;
		ctrl->recovery_attempts = 0;

		LOG_INFO_MSG("INIT", "Initializing controller %d (%s)", i, ctrl->vcan_name);
		/* Note: VCAN interfaces (vcan8-15) are already created by setup_can_gateway() */
		/* Set up socket listener */
		ret = setup_socket_listener(i);
		if (ret != 0) {
			LOG_ERROR_MSG("INIT", "Failed to setup socket for controller %d", i);
			return ret;
		}

		/* Initialize RTSS connection (now a no-op) */
		ret = initialize_rtss_connection(i);
		if (ret != 0) {
			LOG_ERROR_MSG("INIT", "Failed to initialize RTSS connection for controller %d", i);
			return ret;
		}

		/* Configure default baud rate */
		ret = configure_can_baudrate(i, ctrl->current_baud_config);
		if (ret != 0) {
			LOG_WARN_MSG("INIT", "Failed to configure baud rate for controller %d", i);
			/* Continue anyway - default baud rate is set anyway */
		}

		LOG_INFO_MSG("INIT", "Controller %d initialized successfully", i);
	}

	LOG_INFO_MSG("INIT", "All controllers initialized");
	atomic_store(&bRxThreadRunning, 1);
	ret = pthread_create(&RxThreadHandle, NULL, RxThreadHandler, NULL);
	if (ret != 0) {
		atomic_store(&bRxThreadRunning, 0);
		LOG_ERROR_MSG("INIT", "Failed to create RX thread: %d", ret);
		return -ret;
	}
	rx_thread_started = true;
	LOG_INFO_MSG("INIT", "RX thread started successfully");
	return 0;
}

/*
 * @brief Set up socket listener for a controller (CAN-FD ONLY MODE)
 *
 * Creates a SocketCAN socket and binds it to the VCAN interface.
 * Configures the socket for CAN-FD ONLY operation. Classical CAN frames
 * are rejected. All frames must be CAN-FD format.
 *
 * @param controller_id Controller ID (0-7)
 * @return 0 on success, -1 on error
 */
static int setup_socket_listener(int controller_id)
{
	struct can_controller_state *ctrl = &g_daemon_state.controllers[controller_id];
	struct sockaddr_can addr;
	struct ifreq ifr = {0};
	int canfd_on = 1;
	int ret;

	LOG_DEBUG_MSG("SOCKET", "Setting up CAN-FD ONLY socket for %s", ctrl->vcan_name);

	/* Create CAN socket */
	ctrl->socket_fd = socket(PF_CAN, SOCK_RAW, CAN_RAW);
	if (ctrl->socket_fd < 0) {
		int err = errno;
		LOG_SYS_ERROR("SOCKET", "Failed to create CAN socket");
		return -err;
	}

	/* Enable CAN FD support - MANDATORY for this platform */
	ret = setsockopt(ctrl->socket_fd, SOL_CAN_RAW, CAN_RAW_FD_FRAMES, &canfd_on,
			 (socklen_t)sizeof(canfd_on));
	if (ret < 0) {
		int err = errno;
		LOG_SYS_ERROR("SOCKET", "Failed to enable CAN-FD (MANDATORY for this platform)");
		close(ctrl->socket_fd);
		ctrl->socket_fd = -1;
		return -err;
	}

	LOG_INFO_MSG("SOCKET", "CAN-FD mode enabled for %s (classical CAN disabled)", ctrl->vcan_name);

	/* Get interface index */
	snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ctrl->vcan_name);
	ret = ioctl(ctrl->socket_fd, (unsigned long)SIOCGIFINDEX, &ifr);
	if (ret < 0) {
		int err = errno;
		LOG_SYS_ERROR("SOCKET", "Failed to get interface index");
		close(ctrl->socket_fd);
		ctrl->socket_fd = -1;
		return -err;
	}

	/* Bind socket to interface */
	memset(&addr, 0, sizeof(addr));
	addr.can_family = AF_CAN;
	addr.can_ifindex = ifr.ifr_ifindex;

	ret = bind(ctrl->socket_fd, (struct sockaddr *)&addr, (socklen_t)sizeof(addr));
	if (ret < 0) {
		int err = errno;
		LOG_SYS_ERROR("SOCKET", "Failed to bind socket");
		close(ctrl->socket_fd);
		ctrl->socket_fd = -1;
		return -err;
	}

	/* Add socket to file descriptor set */
	FD_SET(ctrl->socket_fd, &g_daemon_state.read_fds);
	if (ctrl->socket_fd > g_daemon_state.max_fd)
		g_daemon_state.max_fd = ctrl->socket_fd;

	LOG_INFO_MSG("SOCKET", "Socket setup complete for %s (fd=%d)",
		     ctrl->vcan_name, ctrl->socket_fd);
	return 0;
}

/*
 * @brief Initialize RTSS mailbox connection
 *
 * This function is now a no-op since we use shared RTSS clients.
 * Shared clients are initialized once in initialize_daemon().
 *
 * @param controller_id Controller ID (0-7)
 * @return 0 on success, -1 on error
 */
static int initialize_rtss_connection(int controller_id)
{
	/* No-op: Shared clients initialized in initialize_daemon() */
	LOG_DEBUG_MSG("RTSS", "Using shared RTSS clients for controller %d", controller_id);
	return 0;
}

/*
 * @brief Process incoming CAN frame
 *
 * Reads a CAN frame from the socket, converts it to a mailbox packet,
 * and sends it to RTSS. This is the main data path for TX frames.
 *
 * @param controller_id Controller ID (0-7)
 * @return 0 on success, -1 on error
 */
static int process_incoming_can_frame(int controller_id)
{
	struct can_controller_state *ctrl = &g_daemon_state.controllers[controller_id];
	struct canfd_frame frame = {0};
	struct can_mb_packet packet;
	ssize_t nbytes;
	int ret;

	/* Read CAN frame from socket */
	nbytes = read(ctrl->socket_fd, &frame, sizeof(frame));
	if (nbytes < 0) {
		int err = errno;
		LOG_SYS_ERROR("SOCKET", "Failed to read CAN frame");
		return -err;
	}

	if (nbytes != CAN_MTU && nbytes != CANFD_MTU) {
		LOG_ERROR_MSG("SOCKET", "Received incomplete CAN frame (%zd bytes)", nbytes);
		return -EMSGSIZE;
	}

	/* Log the received frame */
	if (nbytes == sizeof(struct canfd_frame))
		log_canfd_frame(CAN_LOG_DEBUG, &frame, "RX-FD", controller_id);
	else
		log_can_frame(CAN_LOG_DEBUG, (struct can_frame *)&frame, "RX", controller_id);

	/* Convert SocketCAN frame to mailbox packet */
	ret = convert_socketcan_to_mailbox_packet(&frame, &packet, controller_id, nbytes);
	if (ret != 0) {
		LOG_ERROR_MSG("CONVERT", "Failed to convert frame to packet: %d", ret);
		return ret;
	}

	/* Send packet to RTSS */
	ret = send_packet_to_rtss(&packet, controller_id);
	if (ret != 0) {
		LOG_ERROR_MSG("RTSS", "Failed to send packet to RTSS: %d", ret);
		return ret;
	}

	LOG_DEBUG_MSG("PROCESS", "Successfully processed frame on controller %d", controller_id);
	return 0;
}

/*
 * @brief Convert SocketCAN CAN-FD frame to mailbox packet (FD-ONLY MODE)
 *
 * Converts a SocketCAN CAN-FD frame to the RTSS mailbox packet format.
 * This platform supports ONLY CAN-FD frames. Classical CAN frames are rejected.
 * All frames must have CAN-FD format with flexible data rate capabilities.
 *
 * @param frame Pointer to SocketCAN CAN-FD frame
 * @param packet Pointer to output mailbox packet
 * @param controller_id Controller ID (0-7)
 * @return 0 on success, -1 on error
 */
static int convert_socketcan_to_mailbox_packet(const struct canfd_frame *frame,
						struct can_mb_packet *packet,
						int controller_id, ssize_t nbytes)
{
	bool is_canfd;

	/* Clear the packet structure */
	memset(packet, 0, sizeof(*packet));

	/* Check if this is a CAN-FD frame or classical CAN frame */
	is_canfd = (nbytes == CANFD_MTU);

	if (!is_canfd) {
		/* For now, accept classical CAN frames but log a warning */
		LOG_WARN_MSG("CONVERT", "Classical CAN frame received on CAN-FD platform (controller %d, flags 0x%x) - converting",
			     controller_id, frame->flags);
		/* Treat as classical CAN frame with FD flags set to 0 */
	} else {
		LOG_DEBUG_MSG("CONVERT", "CAN-FD frame received (controller %d)", controller_id);
	}

	/* Set controller ID and command */
	packet->controller_id = (uint8_t)controller_id;
	packet->cmd = CAN_MAILBOX_TX;
	/* Hardware Object ID mapping:
	 * Controller 0->0, 1->5, 2->10, 3->15,
	 * 4->20, 5->25, 6->30, 7->35
	 */
	if (g_daemon_state.controllers[controller_id].use_txfifo)
		packet->hth_object = (uint16_t)(controller_id * 5 + 1);
	else
		packet->hth_object = (uint16_t)(controller_id * 5);

	/* Convert CAN ID */
	packet->data.can_msg.mid = frame->can_id & CAN_EFF_MASK;
	packet->data.can_msg.ext_id = (frame->can_id & CAN_EFF_FLAG) ? true : false;

	/* Convert CAN-FD specific flags */
	packet->data.can_msg.brs = (frame->flags & CANFD_BRS) ? true : false;
	packet->data.can_msg.esi = (frame->flags & CANFD_ESI) ? true : false;
	/* Preserve explicit FD type even when older kernels omit CANFD_FDF. */
	packet->data.can_msg.fd_flags = is_canfd ? (frame->flags | CANFD_FDF) : 0;

	/* Convert data length (CAN-FD supports up to 64 bytes) */
	if (frame->len > CAN_MAILBOX_MAX_DATA_LEN) {
		LOG_ERROR_MSG("CONVERT", "CAN-FD frame data length too large: %d (max %d)",
			      frame->len, CAN_MAILBOX_MAX_DATA_LEN);
		return -EMSGSIZE;
	}
	packet->data.can_msg.len = frame->len;

	/* Copy data */
	memcpy(packet->data.can_msg.data, frame->data, (size_t)frame->len);

	/* Log the CAN-FD conversion */
	LOG_DEBUG_MSG("CONVERT", "CAN-FD frame converted: ID=0x%X, len=%d, BRS=%d, ESI=%d",
		      packet->data.can_msg.mid, packet->data.can_msg.len,
		      packet->data.can_msg.brs, packet->data.can_msg.esi);

	log_mailbox_packet(CAN_LOG_DEBUG, packet, "CONVERT_FD",
			   g_daemon_state.controllers[controller_id].vcan_name);

	return 0;
}

/*
 * @brief Send packet to RTSS mailbox
 *
 * Sends a mailbox packet to RTSS using the RTSS UMD API.
 * This is a placeholder implementation that calls the RTSS API.
 *
 * @param packet Pointer to mailbox packet
 * @param controller_id Controller ID (0-7)
 * @return 0 on success, -1 on error
 */
static int send_packet_to_rtss(const struct can_mb_packet *packet, int controller_id)
{
	int ret;
	struct can_mb_packet writable_packet = *packet;

	/* Validate shared TX handle */
	if (pTxHandle == NULL) {
		LOG_ERROR_MSG("RTSS", "Shared RTSS TX handle not initialized");
		return -ENODEV;
	}

	/* Send packet using shared TX handle via rtss_mb_wrapper */
	ret = rtss_mb_write_shared(pTxHandle, &writable_packet, sizeof(writable_packet));
	if (ret < 0) {
		LOG_ERROR_MSG("RTSS", "Failed to write to RTSS mailbox: %d", ret);
		return ret;
	}

	/* Log successful packet transmission to RTSS */
	LOG_DEBUG_MSG("RTSS", "Sent packet to RTSS for controller %d", controller_id);
	LOG_INFO_MSG("RTSS", "RTSS write completed successfully for controller %d", controller_id);

	return 0;
}

/*
 * @brief Configure CAN baud rate
 *
 * Sends a baud rate configuration command to RTSS.
 *
 * @param controller_id Controller ID (0-7)
 * @param baud_config Baud rate configuration
 * @return 0 on success, -1 on error
 */
static int configure_can_baudrate(int controller_id, enum can_baud_config baud_config)
{
	struct can_controller_state *ctrl = &g_daemon_state.controllers[controller_id];
	struct can_mb_packet packet;
	int ret;

	if (!is_valid_baud_config(baud_config)) {
		LOG_ERROR_MSG("BAUD", "Invalid baud configuration: %d", baud_config);
		return -EINVAL;
	}

	/* Create baud rate configuration packet */
	memset(&packet, 0, sizeof(packet));
	packet.controller_id = (uint8_t)controller_id;
	packet.cmd = CAN_MAILBOX_SET_BAUDRATE;
	packet.data.baudrate = baud_config;

	/* Send configuration to RTSS */
	ret = send_packet_to_rtss(&packet, controller_id);
	if (ret != 0) {
		LOG_ERROR_MSG("BAUD", "Failed to send baud config to RTSS: %d", ret);
		return ret;
	}

	ctrl->current_baud_config = baud_config;
	LOG_INFO_MSG("BAUD", "Configured controller %d baud rate: %s",
		     controller_id, get_baud_config_description(baud_config));
	return 0;
}

/*
 * @brief Convert mailbox packet to SocketCAN frame
 *
 * Converts a RTSS mailbox packet to SocketCAN CAN-FD frame format.
 *
 * @param pPacket Pointer to mailbox packet
 * @param pFrame Pointer to output SocketCAN frame
 * @param nControllerId Controller ID (0-7)
 * @return 0 on success, -1 on error
 */
static int ConvertMailboxPacketToSocketcan(const struct can_mb_packet *pPacket,
					   struct canfd_frame *pFrame,
					   int nControllerId)
{
	(void)nControllerId;
	/* Clear the frame structure */
	memset(pFrame, 0, sizeof(*pFrame));

	/* Convert CAN ID */
	pFrame->can_id = pPacket->data.can_msg.mid;
	if (pPacket->data.can_msg.ext_id)
		pFrame->can_id |= CAN_EFF_FLAG;

	/* Convert CAN-FD specific flags only for CAN-FD frames. */
	if (pPacket->data.can_msg.fd_flags & CANFD_FDF) {
		pFrame->flags = CANFD_FDF;
		if (pPacket->data.can_msg.brs)
			pFrame->flags |= CANFD_BRS;

		if (pPacket->data.can_msg.esi)
			pFrame->flags |= CANFD_ESI;
	}

	/* Convert data length */
	if (pPacket->data.can_msg.len > CAN_MAILBOX_MAX_DATA_LEN) {
		LOG_ERROR_MSG("CONVERT", "Mailbox packet data length too large: %d (max %d)",
			      pPacket->data.can_msg.len, CAN_MAILBOX_MAX_DATA_LEN);
		return -EMSGSIZE;
	}
	pFrame->len = pPacket->data.can_msg.len;

	/* Copy data */
	memcpy(pFrame->data, pPacket->data.can_msg.data, (size_t)pPacket->data.can_msg.len);

	LOG_DEBUG_MSG("CONVERT", "Mailbox packet converted to CAN-FD frame: ID=0x%X, len=%d, BRS=%d, ESI=%d",
		      pFrame->can_id & CAN_EFF_MASK, pFrame->len,
		      (pFrame->flags & CANFD_BRS) ? 1 : 0,
		      (pFrame->flags & CANFD_ESI) ? 1 : 0);

	return 0;
}

static const char *mailbox_error_type_name(enum can_mb_error_msg_type type)
{
	switch (type) {
	case CAN_MSG_TYPE_PROTO_ERR:
		return "protocol";
	case CAN_MSG_TYPE_FUSA_ERR:
		return "functional-safety";
	case CAN_MSG_TYPE_PASSIVE_ERR:
		return "error-passive";
	case CAN_MSG_TYPE_BUS_OFF_ERR:
		return "bus-off";
	default:
		return "unknown";
	}
}

static const char *can_protocol_error_name(enum can_error_type error)
{
	switch (error) {
	case CAN_ERROR_BIT_MONITORING1:
		return "bit-monitoring-recessive";
	case CAN_ERROR_BIT_MONITORING0:
		return "bit-monitoring-dominant";
	case CAN_ERROR_BIT:
		return "bit";
	case CAN_ERROR_CHECK_ACK_FAILED:
		return "ack-failed";
	case CAN_ERROR_ACK_DELIMITER:
		return "ack-delimiter";
	case CAN_ERROR_ARBITRATION_LOST:
		return "arbitration-lost";
	case CAN_ERROR_OVERLOAD:
		return "overload";
	case CAN_ERROR_CHECK_FORM_FAILED:
		return "form";
	case CAN_ERROR_CHECK_STUFFING_FAILED:
		return "stuffing";
	case CAN_ERROR_CHECK_CRC_FAILED:
		return "crc";
	case CAN_ERROR_BUS_LOCK:
		return "bus-lock";
	default:
		return "unknown";
	}
}

static const char *mailbox_error_name(const struct can_mb_error *error)
{
	if (error->error_msg_type == CAN_MSG_TYPE_PROTO_ERR)
		return can_protocol_error_name(error->proto_err_info);

	return mailbox_error_type_name(error->error_msg_type);
}

static void record_forwarded_frame(const struct canfd_frame *frame, int controller_id,
				   uint64_t read_done_ns, uint64_t send_done_ns)
{
	struct rx_stats *stats = &g_daemon_state.rx_stats;

	record_duration(&stats->read_to_vcan, read_done_ns, send_done_ns);
	stats->forwarded_packets++;
	log_canfd_frame(CAN_LOG_DEBUG, frame, "TX_TO_SOCKETCAN", controller_id);
}

static void send_vcan_batch(int controller_id, struct vcan_tx_batch *batch, uint64_t read_done_ns)
{
	struct rx_stats *stats = &g_daemon_state.rx_stats;
	struct can_controller_state *ctrl = &g_daemon_state.controllers[controller_id];
	unsigned int sent = 0;
	unsigned int i;
	int ret;

	memset(batch->messages, 0, sizeof(batch->messages));
	for (i = 0; i < batch->count; i++) {
		batch->iovecs[i].iov_base = &batch->frames[i];
		batch->iovecs[i].iov_len = sizeof(batch->frames[i]);
		batch->messages[i].msg_hdr.msg_iov = &batch->iovecs[i];
		batch->messages[i].msg_hdr.msg_iovlen = 1;
	}
	while (sent < batch->count && atomic_load(&bRxThreadRunning)) {
		uint64_t send_done_ns;

		stats->socket_send_calls++;
		ret = sendmmsg(ctrl->socket_fd, &batch->messages[sent], batch->count - sent, 0);
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			stats->socket_write_errors += batch->count - sent;
			LOG_SYS_ERROR("RX_THREAD", "Failed to send CAN frame batch");
			return;
		}
		if (!ret || (unsigned int)ret > batch->count - sent) {
			stats->socket_write_errors += batch->count - sent;
			LOG_ERROR_MSG("RX_THREAD", "Invalid socket batch result: %d", ret);
			return;
		}
		send_done_ns = monotonic_ns();
		for (i = sent; i < sent + (unsigned int)ret; i++) {
			if (batch->messages[i].msg_len != sizeof(batch->frames[i])) {
				stats->socket_partial_writes++;
				LOG_WARN_MSG("RX_THREAD",
					     "Partial CAN frame write: %u of %zu bytes",
					     batch->messages[i].msg_len, sizeof(batch->frames[i]));
				continue;
			}
			record_forwarded_frame(&batch->frames[i], controller_id, read_done_ns,
					       send_done_ns);
		}
		sent += (unsigned int)ret;
	}
}

static void forward_vcan_frame(int controller_id, const struct canfd_frame *frame,
			       uint64_t read_done_ns)
{
	struct rx_stats *stats = &g_daemon_state.rx_stats;
	ssize_t size;

	do {
		stats->socket_send_calls++;
		size = write(g_daemon_state.controllers[controller_id].socket_fd, frame,
			     sizeof(*frame));
	} while (size < 0 && errno == EINTR && atomic_load(&bRxThreadRunning));
	if (size < 0) {
		stats->socket_write_errors++;
		LOG_SYS_ERROR("RX_THREAD", "Failed to write CAN frame to socket");
	} else if (size != (ssize_t)sizeof(*frame)) {
		stats->socket_partial_writes++;
		LOG_WARN_MSG("RX_THREAD", "Partial CAN frame write: %zd of %zu bytes", size,
			     sizeof(*frame));
	} else {
		record_forwarded_frame(frame, controller_id, read_done_ns, monotonic_ns());
	}
}

/* Shared RX has one reader; mailbox resources are closed only after it joins. */
static void *RxThreadHandler(void *pArg)
{
	struct can_mb_packet packets[RX_MAILBOX_ITEMS];
	struct vcan_tx_batch batches[MAX_CAN_CONTROLLERS];
	const struct rx_config config = g_daemon_state.rx_config;
	struct rx_stats *stats = &g_daemon_state.rx_stats;
	size_t buffer_size = config.batch_tx ? sizeof(packets) : sizeof(packets[0]);

	(void)pArg;
	configure_rx_thread_scheduler(&config);
	LOG_INFO_MSG("RX_THREAD", "RX thread started (timeout=%d ms, batch_tx=%d)",
		     config.timeout_ms, config.batch_tx);
	while (atomic_load(&bRxThreadRunning)) {
		uint64_t read_start_ns, read_done_ns;
		unsigned int count, i;
		int ret;

		sample_rx_occupancy();
		read_start_ns = monotonic_ns();
		stats->read_calls++;
		ret = rtss_mb_read_timed(pRxHandle, packets, buffer_size, config.timeout_ms);
		read_done_ns = monotonic_ns();
		record_duration(&stats->mailbox_call, read_start_ns, read_done_ns);
		if (!atomic_load(&bRxThreadRunning))
			break;
		if (ret == -EINTR) {
			stats->interrupts++;
			continue;
		}
		if (ret == -ETIMEDOUT || ret == -EAGAIN || ret == 0) {
			if (ret == -ETIMEDOUT)
				stats->timeouts++;
			else
				stats->empty_reads++;
			if (config.timeout_ms == 0)
				usleep(NONBLOCKING_RX_RETRY_DELAY_US);
			continue;
		}
		if (ret < 0) {
			stats->read_errors++;
			LOG_ERROR_MSG("RX_THREAD", "Failed to read RX mailbox: %d", ret);
			usleep(100000);
			continue;
		}
		if ((size_t)ret > buffer_size || (size_t)ret % sizeof(packets[0])) {
			stats->malformed_reads++;
			LOG_ERROR_MSG("RX_THREAD", "Invalid mailbox read size: %d (buffer=%zu)",
				      ret, buffer_size);
			continue;
		}
		count = (unsigned int)((size_t)ret / sizeof(packets[0]));
		stats->read_packets += count;
		stats->read_bytes += (unsigned int)ret;
		if (config.batch_tx)
			memset(batches, 0, sizeof(batches));
		for (i = 0; i < count && atomic_load(&bRxThreadRunning); i++) {
			struct can_mb_packet *packet = &packets[i];
			struct canfd_frame frame;
			int id = packet->controller_id;
			struct can_controller_state *ctrl;

			if (id >= MAX_CAN_CONTROLLERS) {
				stats->invalid_controller++;
				LOG_ERROR_MSG("RX_THREAD", "Invalid controller ID: %d", id);
				continue;
			}
			ctrl = &g_daemon_state.controllers[id];
			if (!ctrl->is_enabled) {
				stats->disabled_controller++;
				LOG_WARN_MSG("RX_THREAD", "Packet for disabled controller %d", id);
				continue;
			}
			log_mailbox_packet(CAN_LOG_DEBUG, packet, "RX_FROM_RTSS", ctrl->vcan_name);
			switch (packet->cmd) {
			case CAN_MAILBOX_SD_READY:
			case CAN_MAILBOX_SET_BAUDRATE:
				stats->control_packets++;
				LOG_INFO_MSG("RX_THREAD", "Control packet %d for controller %d",
					     packet->cmd, id);
				continue;
			case CAN_MAILBOX_ERROR:
				stats->error_packets++;
				LOG_ERROR_MSG("RX_THREAD",
					      "CAN %s (ctrl=%d type=%d proto=%d state=%d)",
					      mailbox_error_name(&packet->data.error), id,
					      packet->data.error.error_msg_type,
					      packet->data.error.proto_err_info,
					      packet->data.error.err_state_info);
				continue;
			case CAN_MAILBOX_RX:
				stats->rx_packets++;
				break;
			default:
				stats->unexpected_packets++;
				LOG_WARN_MSG("RX_THREAD", "Unexpected command %d for controller %d",
					     packet->cmd, id);
				continue;
			}
			if (ctrl->socket_fd < 0) {
				stats->unavailable_socket++;
				LOG_ERROR_MSG("RX_THREAD", "No socket for controller %d", id);
				continue;
			}
			ret = ConvertMailboxPacketToSocketcan(packet, &frame, id);
			if (ret < 0) {
				stats->conversion_errors++;
				LOG_ERROR_MSG("RX_THREAD",
					      "Frame conversion failed for controller %d: %d", id,
					      ret);
				continue;
			}
			if (config.batch_tx)
				batches[id].frames[batches[id].count++] = frame;
			else
				forward_vcan_frame(id, &frame, read_done_ns);
		}
		if (config.batch_tx)
			for (i = 0; i < MAX_CAN_CONTROLLERS; i++)
				if (batches[i].count)
					send_vcan_batch((int)i, &batches[i], read_done_ns);
	}
	LOG_INFO_MSG("RX_THREAD", "RX thread exiting");
	return NULL;
}

static void log_rx_statistics(void)
{
	const struct rx_stats *s = &g_daemon_state.rx_stats;
	const struct duration_stats *read = &s->mailbox_call, *forward = &s->read_to_vcan;

	LOG_ERROR_MSG("RX_STATS",
		      "mailbox: calls=%" PRIu64 " packets=%" PRIu64 " bytes=%" PRIu64
		      " timeouts=%" PRIu64 " interrupts=%" PRIu64 " empty=%" PRIu64
		      " errors=%" PRIu64 " malformed=%" PRIu64,
		      s->read_calls, s->read_packets, s->read_bytes, s->timeouts, s->interrupts,
		      s->empty_reads, s->read_errors, s->malformed_reads);
	LOG_ERROR_MSG("RX_STATS",
		      "occupancy: item_size=%d capacity_items=%d max_sampled_items=%" PRIu64
		      " queries=%" PRIu64 " errors=%" PRIu64 " eventfd_notifications=unavailable",
		      s->item_size, s->capacity_items, s->max_valid_items, s->occupancy_queries,
		      s->occupancy_errors);
	LOG_ERROR_MSG("RX_STATS",
		      "forwarding: rx=%" PRIu64 " forwarded=%" PRIu64 " invalid=%" PRIu64
		      " disabled=%" PRIu64 " no_socket=%" PRIu64 " control=%" PRIu64
		      " error=%" PRIu64 " unexpected=%" PRIu64 " convert_errors=%" PRIu64
		      " write_errors=%" PRIu64 " partial_writes=%" PRIu64 " socket_calls=%" PRIu64,
		      s->rx_packets, s->forwarded_packets, s->invalid_controller,
		      s->disabled_controller, s->unavailable_socket, s->control_packets,
		      s->error_packets, s->unexpected_packets, s->conversion_errors,
		      s->socket_write_errors, s->socket_partial_writes, s->socket_send_calls);
	LOG_ERROR_MSG("RX_TIMING",
		      "mailbox_call_including_wait: avg_ns=%" PRIu64 " max_ns=%" PRIu64
		      " samples=%" PRIu64 "; read_return_to_socket: avg_ns=%" PRIu64
		      " max_ns=%" PRIu64 " samples=%" PRIu64 "; internal_libmb_timing=unavailable",
		      read->samples ? read->total_ns / read->samples : 0, read->max_ns,
		      read->samples, forward->samples ? forward->total_ns / forward->samples : 0,
		      forward->max_ns, forward->samples);
}

/*
 * @brief Signal handler for graceful shutdown
 *
 * Handles SIGTERM, SIGINT, and SIGHUP signals.
 *
 * @param sig Signal number
 */
static void signal_handler(int sig)
{
	if (sig == SIGTERM || sig == SIGINT)
		shutdown_requested = 1;
	else if (sig == SIGHUP)
		reload_requested = 1;
}

static void handle_pending_signals(void)
{
	int i;

	if (shutdown_requested) {
		LOG_INFO_MSG("SIGNAL", "Received shutdown request");
		g_daemon_state.running = 0;
		return;
	}
	if (!reload_requested)
		return;
	reload_requested = 0;
	LOG_INFO_MSG("SIGNAL", "Reloading configuration after SIGHUP");
	if (load_configuration(CONFIG_FILE_PATH) != 0) {
		LOG_ERROR_MSG("SIGNAL", "Configuration reload failed; keeping current settings");
		return;
	}
	for (i = 0; i < MAX_CAN_CONTROLLERS; i++)
		if (g_daemon_state.controllers[i].is_enabled &&
		    configure_can_baudrate(i, g_daemon_state.controllers[i].current_baud_config) !=
			0)
			LOG_WARN_MSG("SIGNAL", "Failed to reconfigure controller %d baud rate", i);
}

/*
 * @brief Clean up daemon resources
 *
 * Closes sockets, RTSS connections, cleans up CAN gateway, and cleans up all resources.
 */
static void cleanup_daemon(void)
{
	int i;
	int ret;

	LOG_INFO_MSG("CLEANUP", "Cleaning up daemon resources");

	/* Stop RX thread:
	 * 1. Clear the flag so the thread exits cleanly after its current read.
	 * 2. pthread_cancel() interrupts the blocking rtss_mb_read() if the
	 *    library uses a POSIX cancellation point (e.g. read/poll syscall).
	 *    It is a no-op backstop for mailbox implementations that do not.
	 */
	if (rx_thread_started) {
		LOG_INFO_MSG("CLEANUP", "Stopping RX thread");
		atomic_store(&bRxThreadRunning, 0);
		ret = pthread_cancel(RxThreadHandle);
		if (ret != 0 && ret != ESRCH)
			LOG_ERROR_MSG("CLEANUP", "Failed to cancel RX thread: %s", strerror(ret));
		ret = pthread_join(RxThreadHandle, NULL);
		if (ret != 0) {
			LOG_FATAL_MSG("CLEANUP",
				      "Failed to join RX thread: %s; keeping its resources open",
				      strerror(ret));
			return;
		}
		rx_thread_started = false;
		LOG_INFO_MSG("CLEANUP", "RX thread stopped");
		log_rx_statistics();
	}

	/* Close shared RTSS mailbox handles */
	if (pTxHandle != NULL) {
		LOG_INFO_MSG("CLEANUP", "Closing shared RTSS TX handle");
		rtss_mb_close_shared(&pTxHandle);
	}

	if (pRxHandle != NULL) {
		LOG_INFO_MSG("CLEANUP", "Closing shared RTSS RX handle");
		rtss_mb_close_shared(&pRxHandle);
	}

	/* Close controller sockets */
	for (i = 0; i < MAX_CAN_CONTROLLERS; i++) {
		struct can_controller_state *ctrl = &g_daemon_state.controllers[i];

		if (ctrl->socket_fd >= 0) {
			close(ctrl->socket_fd);
			ctrl->socket_fd = -1;
		}
	}

	/* Clean up CAN gateway */
	cleanup_can_gateway();

	LOG_INFO_MSG("CLEANUP", "Daemon cleanup complete");
	log_cleanup();
}

/*
 * @brief Parse command line arguments
 *
 * @param argc Argument count
 * @param argv Argument vector
 * @return 0 on success, -1 on error
 */
static int parse_command_line(int argc, char *argv[])
{
	int opt;
	static struct option long_options[] = {
		{"debug", no_argument, 0, 'd'},
		{"config", required_argument, 0, 'c'},
		{"help", no_argument, 0, 'h'},
		{0, 0, 0, 0}
	};

	/* Set default logging configuration */
	g_daemon_state.log_config.min_level = CAN_LOG_INFO;
	g_daemon_state.log_config.destinations = LOG_DEST_SYSLOG;
	g_daemon_state.log_config.enable_timestamps = 1;
	g_daemon_state.log_config.enable_colors = 0;
	snprintf(g_daemon_state.log_config.log_file_path,
		 sizeof(g_daemon_state.log_config.log_file_path), "/var/log/can_mb_daemon.log");
	g_daemon_state.log_config.max_file_size = 10 * 1024 * 1024; /* 10MB */

	while ((opt = getopt_long(argc, argv, "dc:h", long_options, NULL)) != -1) {
		switch (opt) {
		case 'd':
			g_daemon_state.debug_mode = 1;
			g_daemon_state.log_config.min_level = CAN_LOG_DEBUG;
			g_daemon_state.log_config.destinations |= LOG_DEST_CONSOLE;
			g_daemon_state.log_config.enable_colors = 1;
			break;
		case 'c':
			/* Config file will be loaded later */
			break;
		case 'h':
			print_usage(argv[0]);
			exit(EXIT_SUCCESS);
		default:
			print_usage(argv[0]);
			return -EINVAL;
		}
	}

	return 0;
}

/*
 * @brief Print usage information
 *
 * @param program_name Program name
 */
static void print_usage(const char *program_name)
{
	printf("Usage: %s [OPTIONS]\n", program_name);
	printf("CAN Mailbox Daemon - Bridges SocketCAN and RTSS mailbox.\n\n");
	printf("Options:\n");
	printf("  -d, --debug          Enable debug mode\n");
	printf("  -c, --config FILE    Configuration file path\n");
	printf("  -h, --help           Show this help message\n");
	printf("\nExample:\n");
	printf("  %s --debug\n", program_name);
	printf("  %s --config /etc/can_mb_daemon/custom.conf\n", program_name);
}

/*
 * @brief Load configuration from file
 *
 * Detects the board controller count and loads per-controller baud rate settings.
 * Simple INI-style parser that reads controller_X_baudrate=Y entries.
 *
 * @param config_file Configuration file path
 * @return 0 on success, -1 on error (non-fatal - uses defaults)
 */
/* 0: unrelated key, 1: parsed RX setting, negative: malformed RX setting. */
static int parse_rx_setting(const char *line, struct rx_config *config)
{
	struct {
		const char *key;
		int *value;
		long min, max;
	} options[] = {
	    {"timeout_ms", &config->timeout_ms, -1, INT_MAX},
	    {"batch_tx", &config->batch_tx, 0, 1},
	    {"scheduler_change", &config->scheduler_change, 0, 1},
	    {"rx_cpu", &config->rx_cpu, 0, CPU_SETSIZE - 1},
	    {"scheduler_priority", &config->scheduler_priority, 1, 99},
	    {"nice_level", &config->nice_level, -20, 19},
	};
	size_t i;

	line += strspn(line, " \t");
	if (!strncmp(line, "scheduler_policy", strlen("scheduler_policy"))) {
		const char *value = line + strlen("scheduler_policy");

		if (*value != '=' && *value != ' ' && *value != '\t' && *value != '\0' &&
		    *value != '\n')
			return 0;
		value += strspn(value, " \t");
		if (*value++ != '=')
			return -EINVAL;
		value += strspn(value, " \t");
		if (strncmp(value, "SCHED_RR", strlen("SCHED_RR")))
			return -EINVAL;
		value += strlen("SCHED_RR");
		value += strspn(value, " \t\r\n");
		if (*value && *value != '#' && *value != ';')
			return -EINVAL;
		config->scheduler_policy = SCHED_RR;
		return 1;
	}
	for (i = 0; i < ARRAY_SIZE(options); i++) {
		const char *value;
		char *end;
		long number;
		size_t key_len = strlen(options[i].key);

		if (strncmp(line, options[i].key, key_len))
			continue;
		value = line + key_len;
		if (*value != '=' && *value != ' ' && *value != '\t' && *value != '\0' &&
		    *value != '\n')
			continue;
		value += strspn(value, " \t");
		if (*value++ != '=')
			return -EINVAL;
		errno = 0;
		number = strtol(value, &end, 10);
		if (end == value || errno == ERANGE || number < options[i].min ||
		    number > options[i].max)
			return -EINVAL;
		end += strspn(end, " \t\r\n");
		if (*end && *end != '#' && *end != ';')
			return -EINVAL;
		*options[i].value = (int)number;
		return 1;
	}
	return 0;
}

static int load_configuration(const char *config_file)
{
	FILE *fp;
	char line[256];
	int controller_id;
	int baud_config;
	int configs_loaded = 0;
	int line_number = 0;
	int parse_errors = 0;
	int i;
	int active_controllers = 0;
	struct rx_config requested_rx = rx_defaults;
	int baud_configs[MAX_CAN_CONTROLLERS], txfifo[MAX_CAN_CONTROLLERS];
	int previous_active = g_daemon_state.active_controllers;
	int ret;

	LOG_INFO_MSG("CONFIG", "Loading configuration from %s", config_file);
	for (i = 0; i < MAX_CAN_CONTROLLERS; i++) {
		baud_configs[i] = g_daemon_state.controllers[i].current_baud_config;
		txfifo[i] = g_daemon_state.controllers[i].use_txfifo;
	}

	fp = fopen(config_file, "r");
	if (!fp) {
		int err = errno;
		LOG_ERROR_MSG("CONFIG", "Config file %s open failed", config_file);
		/* Show default baud rates for all controllers */
		for (i = 0; i < MAX_CAN_CONTROLLERS; i++) {
			LOG_INFO_MSG("CONFIG", "Controller %d: using existing baud config = %d (%s)",
				      i,
				      g_daemon_state.controllers[i].current_baud_config,
				      get_baud_config_description(g_daemon_state.controllers[i].current_baud_config));
		}
		return -err;
	}

	while (fgets(line, (int)sizeof(line), fp)) {
		line_number++;
		/* Skip comments and empty lines */
		if (line[0] == '#' || line[0] == '\n' || line[0] == '[')
			continue;

		ret = parse_rx_setting(line, &requested_rx);
		if (ret != 0) {
			if (ret < 0) {
				LOG_ERROR_MSG("CONFIG", "Line %d: Invalid RX configuration setting",
					      line_number);
				parse_errors++;
			}
			continue;
		}

		/* Parse: controller_X_baudrate=Y */
		int scan_result = sscanf(line, "controller_%d_baudrate=%d",
					 &controller_id, &baud_config);

		if (scan_result == 2) {
			/* Successfully parsed - validate controller ID */
			if (controller_id < 0 || controller_id >= MAX_CAN_CONTROLLERS) {
				LOG_ERROR_MSG("CONFIG", "Line %d: Invalid controller ID %d (valid: 0-%d), skipping",
					    line_number, controller_id, MAX_CAN_CONTROLLERS - 1);
				parse_errors++;
				continue;
			}
			/* Validate baud configuration */
			if (!is_valid_baud_config(baud_config)) {
				LOG_ERROR_MSG("CONFIG", "Line %d: Invalid baud config %d for controller %d (valid: 0-8), skipping",
					    line_number, baud_config, controller_id);
				parse_errors++;
				continue;
			}
			/* Both valid - apply configuration */
			baud_configs[controller_id] = baud_config;
			LOG_INFO_MSG("CONFIG", "Controller %d: baud config = %d (%s)",
				    controller_id, baud_config,
				    get_baud_config_description(baud_config));
			configs_loaded++;
		} else if (sscanf(line, "controller_%d_txfifo=%d",
				  &controller_id, &baud_config) == 2) {
			/* Parse: controller_X_txfifo=Y (0=TxBuffer, 1=TxFIFO) */
			if (controller_id < 0 || controller_id >= MAX_CAN_CONTROLLERS) {
				LOG_ERROR_MSG("CONFIG",
					    "Line %d: Invalid controller ID %d, skipping",
					    line_number, controller_id);
				parse_errors++;
			} else if (baud_config < 0 || baud_config > 1) {
				LOG_ERROR_MSG("CONFIG",
					    "Line %d: Invalid txfifo %d for controller %d (valid: 0-1)",
					    line_number, baud_config, controller_id);
				parse_errors++;
			} else {
				txfifo[controller_id] = baud_config;
				LOG_INFO_MSG("CONFIG", "Controller %d: TX buffer type = %s",
					    controller_id, baud_config ? "TxFIFO" : "TxBuffer");
			}
		} else {
			/* sscanf failed - check if it's a malformed controller line */
			char *trimmed = line;
			while (*trimmed == ' ' || *trimmed == '\t')
				trimmed++;

			if (*trimmed != '\0' && *trimmed != '\n' &&
			    strstr(trimmed, "controller_") != NULL) {
				LOG_ERROR_MSG("CONFIG", "Line %d: Malformed configuration line, skipping: %.50s",
					    line_number, trimmed);
				parse_errors++;
			}
		}
	}

	fclose(fp);

	if (parse_errors != 0) {
		LOG_INFO_MSG("CONFIG", "Configuration file parsing errors occurred with %d errors",
			     parse_errors);
		return -EINVAL;
	}

	/* Read the runtime board model on every configuration load. */
	ret = select_active_controllers_from_model();
	if (ret != 0)
		return ret;

	if (rx_thread_started) {
		if (memcmp(&requested_rx, &g_daemon_state.rx_config, sizeof(requested_rx)))
			LOG_WARN_MSG("CONFIG", "RX setting changes require a daemon restart");
		if (g_daemon_state.active_controllers != previous_active)
			LOG_WARN_MSG("CONFIG", "Controller count change requires a daemon restart");
		g_daemon_state.active_controllers = previous_active;
	} else {
		g_daemon_state.rx_config = requested_rx;
		LOG_INFO_MSG("CONFIG", "RX settings: timeout=%d ms batch_tx=%d scheduler_change=%d",
			     requested_rx.timeout_ms, requested_rx.batch_tx,
			     requested_rx.scheduler_change);
	}

	active_controllers = g_daemon_state.active_controllers;
	/* Internal VCAN nodes follow the active user VCAN nodes. */
	for (i = 0; i < MAX_CAN_CONTROLLERS; i++) {
		g_daemon_state.controllers[i].current_baud_config =
		    (enum can_baud_config)baud_configs[i];
		g_daemon_state.controllers[i].use_txfifo = txfifo[i];
		if (!rx_thread_started) {
			g_daemon_state.controllers[i].is_enabled = (i < active_controllers);
			g_daemon_state.controllers[i].vcan_base_index = active_controllers;
		}
	}

	LOG_INFO_MSG("CONFIG", "Active controllers: %d, Disabled controllers: %d",
		     active_controllers, MAX_CAN_CONTROLLERS - active_controllers);

	return 0;
}

/*
 * Read the runtime model, identify the board, and select its controller count.
 */
static int select_active_controllers_from_model(void)
{
	char model[DEVICE_TREE_MODEL_MAX_LEN];
	enum board_model board = BOARD_MODEL_UNKNOWN;
	FILE *fp;
	size_t model_len;
	int active_controllers;

	fp = fopen(DEVICE_TREE_MODEL_PATH, "rb");
	if (!fp) {
		int err = errno;

		LOG_ERROR_MSG("BOARD", "Unable to open %s: %s", DEVICE_TREE_MODEL_PATH,
			      strerror(err));
		return -err;
	}

	model_len = fread(model, (size_t)1, sizeof(model) - 1, fp);
	if (ferror(fp)) {
		LOG_ERROR_MSG("BOARD", "Failed to read %s", DEVICE_TREE_MODEL_PATH);
		fclose(fp);
		return -EIO;
	}
	fclose(fp);

	if (model_len < 2 || model_len == sizeof(model) - 1 ||
	    model[model_len - 1] != '\0' ||
	    memchr(model, '\0', model_len - 1) != NULL) {
		LOG_ERROR_MSG("BOARD", "Empty, malformed, or oversized device model");
		return -EINVAL;
	}
	model[--model_len] = '\0';

	/* strcasestr compares case-insensitively; check IFP before plain EVK. */
	if (strcasestr(model, LEMANS_EVK_IFP))
		board = BOARD_MODEL_LEMANS_EVK_IFP;
	else if (strcasestr(model, MONACO_EVK_IFP))
		board = BOARD_MODEL_MONACO_EVK_IFP;
	else if (strcasestr(model, LEMANS_EVK))
		board = BOARD_MODEL_LEMANS_EVK;
	else if (strcasestr(model, MONACO_EVK))
		board = BOARD_MODEL_MONACO_EVK;

	switch (board) {
	case BOARD_MODEL_LEMANS_EVK_IFP:
		active_controllers = 8;
		break;
	case BOARD_MODEL_MONACO_EVK_IFP:
		active_controllers = 4;
		break;
	case BOARD_MODEL_LEMANS_EVK:
	case BOARD_MODEL_MONACO_EVK:
		active_controllers = 1;
		break;
	case BOARD_MODEL_UNKNOWN:
	default:
		active_controllers = 0;
		LOG_ERROR_MSG("BOARD", "Unsupported device model '%s'; no active controller mapping",
			      model);
		return -ENODEV;
	}

	g_daemon_state.active_controllers = active_controllers;
	LOG_INFO_MSG("BOARD", "Detected model '%s'; selected active_controllers=%d",
		     model, active_controllers);
	return 0;
}
