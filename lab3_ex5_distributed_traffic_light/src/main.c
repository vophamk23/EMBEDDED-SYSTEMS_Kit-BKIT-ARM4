/*
 * ============================================================================
 * BKIT ARM4 - HỆ THỐNG NHÚNG - LAB 3: GIAO TIẾP CAN-BUS
 * BÀI TẬP 5: HỆ THỐNG ĐÈN GIAO THÔNG PHÂN TÁN QUA CAN (BÀI TỔNG HỢP)
 * ============================================================================
 *
 * 1. KIẾN TRÚC PHÂN TÁN HAI NODE TRÊN BUS CAN (500 kbit/s):
 *    - Kit A (Controller - Bộ điều khiển trung tâm):
 *      + Chạy máy trạng thái đèn giao thông (ĐỎ 7s -> XANH 5s -> VÀNG 2s;
 *        pha XANH sáng tối thiểu 2s, rút ngắn ngay khi có yêu cầu qua đường).
 *      + Kit A không tự điều khiển Y0/Y1 trên board mình.
 *      + Định kỳ mỗi 500 ms VÀ ngay mỗi khi đổi pha, gửi frame ID 0x100:
 *        data[0] = pha (0: ĐỎ, 1: XANH, 2: VÀNG),
 *        data[1] = số giây còn lại,
 *        data[2] = seq.
 *    - Kit B (Display - Bộ hiển thị & Nút qua đường):
 *      + Nhận frame 0x100 và điều khiển Y0/Y1 (Y0 = ĐỎ, Y1 = XANH, Y0+Y1 = VÀNG),
 *        in pha và số giây còn lại.
 *      + Nút qua đường giả lập bằng k_timer one-shot (lần đầu ở 10s, sau đó
 *        14s, 8s, 17s lặp lại): phát yêu cầu 0x110 (data[0] = req_seq).
 *      + Kit A trả lời 0x111 (data[0] = req_seq, data[1] = 1 chấp nhận / 0 bỏ qua);
 *        Kit B nhận và in kết quả.
 *
 * 2. AN TOÀN KHI MẤT LIÊN LẠC (FAIL-SAFE TRÊN KIT B):
 *    - Dùng Semaphore có timeout (k_sem_take với K_SECONDS(2)):
 *      + Nếu 2s không nhận được frame 0x100 -> chuyển sang VÀNG NHẤP NHÁY
 *        (Y0 + Y1 cùng sáng 500 ms / tắt 500 ms) và in thông báo FAIL-SAFE.
 *      + Phục hồi trở lại bình thường ngay tức khắc khi nhận lại được 0x100.
 *
 * 3. YÊU CẦU HỆ THỐNG CHUNG TRÊN CẢ HAI KIT:
 *    - LED3 (PE4) nháy chu kỳ 1s làm heartbeat.
 *    - Ghi log tập trung qua một thread_logger duy nhất (Priority thấp nhất = 10)
 *      nhận sự kiện từ Message Queue log_q (như Bài 5, Lab 2).
 *    - Giám sát trạng thái vật lý bus CAN qua can_set_state_change_callback().
 *    - Hỗ trợ chế độ DUAL_ROLE_LOOPBACK = 1 (chạy cả 2 vai trò trên 1 kit ở
 *      CAN_MODE_LOOPBACK, tự động kiểm tra Fail-safe bằng k_thread_suspend()
 *      thread của Kit A trong 5s).
 * ============================================================================
 */

#include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/can.h>
#include <zephyr/drivers/gpio.h>

/* CẤU HÌNH VAI TRÒ */
#define ROLE_KIT_A 1 /* Kit A: Bộ điều khiển trung tâm (Controller) */
#define ROLE_KIT_B 2 /* Kit B: Bộ hiển thị & Nút qua đường (Display) */

/*
 * CHỌN VAI TRÒ KHI NẠP BOARD:
 * - Chạy 2 kit trên bus thật: Đặt DUAL_ROLE_LOOPBACK = 0,
 *   nạp Kit A với NODE_ROLE = ROLE_KIT_A, nạp Kit B với NODE_ROLE = ROLE_KIT_B.
 * - Chạy 1 kit tự kiểm tra (Loopback): Đặt DUAL_ROLE_LOOPBACK = 1.
 */
#ifndef DUAL_ROLE_LOOPBACK
#define DUAL_ROLE_LOOPBACK 0
#endif

#ifndef NODE_ROLE
#define NODE_ROLE          ROLE_KIT_A
#endif

/* Định danh CAN ID trong giao thức */
#define CAN_ID_TRAFFIC_STATE 0x100 /* Kit A -> Kit B: [pha, giay_con_lai, seq] */
#define CAN_ID_PED_REQ       0x110 /* Kit B -> Kit A: [req_seq] */
#define CAN_ID_PED_RESP      0x111 /* Kit A -> Kit B: [req_seq, accepted] */

/* Các pha đèn giao thông */
enum traffic_phase {
	PHASE_RED    = 0,
	PHASE_GREEN  = 1,
	PHASE_YELLOW = 2,
};

static const char *phase_to_str(uint8_t phase)
{
	switch (phase) {
	case PHASE_RED:    return "DO";
	case PHASE_GREEN:  return "XANH";
	case PHASE_YELLOW: return "VANG";
	default:           return "?";
	}
}

static const char *can_state_to_str(enum can_state s)
{
	switch (s) {
	case CAN_STATE_ERROR_ACTIVE:  return "ERROR-ACTIVE";
	case CAN_STATE_ERROR_WARNING: return "ERROR-WARNING";
	case CAN_STATE_ERROR_PASSIVE: return "ERROR-PASSIVE";
	case CAN_STATE_BUS_OFF:       return "BUS-OFF";
	default:                      return "STOPPED";
	}
}

/* Thiết bị CAN và GPIO trên Kit BKIT ARM4 */
static const struct device *const can_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_canbus));
static const struct gpio_dt_spec led3 = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios); /* PE4 */
static const struct gpio_dt_spec y0   = GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios); /* PE5: ĐỎ */
static const struct gpio_dt_spec y1   = GPIO_DT_SPEC_GET(DT_ALIAS(led2), gpios); /* PE6: XANH */

/* Hàng đợi nhận frame CAN */
CAN_MSGQ_DEFINE(traffic_rx_msgq, 16);

/*
 * ============================================================================
 * KIẾN TRÚC GHI LOG TẬP TRUNG (CENTRALIZED LOGGER - MỘT THREAD DUY NHẤT IN UART)
 * Mọi thread và ISR đẩy sự kiện vào log_q bằng K_NO_WAIT; chỉ thread_logger
 * (ưu tiên thấp nhất = 10) gọi printf().
 * ============================================================================
 */
enum log_evt_type {
	LOG_KIT_A_PHASE = 1,    /* Kit A chuyển sang pha mới */
	LOG_KIT_A_PED_DECISION, /* Kit A xử lý yêu cầu 0x110 (chấp nhận / bỏ qua) */
	LOG_KIT_B_RX_STATE,     /* Kit B nhận frame trạng thái 0x100 */
	LOG_KIT_B_PED_SEND,     /* Kit B bấm nút gửi yêu cầu 0x110 */
	LOG_KIT_B_PED_RESP,     /* Kit B nhận phản hồi 0x111 */
	LOG_KIT_B_FAILSAFE_ON,  /* Kit B mất liên lạc > 2s -> Vàng nhấp nháy */
	LOG_KIT_B_FAILSAFE_OFF, /* Kit B nhận lại 0x100 -> Phục hồi */
	LOG_CAN_BUS_STATE,      /* Sự kiện đổi trạng thái vật lý bus CAN */
	LOG_CAN_TX_ERR,         /* Cảnh báo lỗi gửi frame CAN */
	LOG_LOOPBACK_SUSPEND,   /* Thông báo test tạm dừng/phục hồi Kit A (Loopback) */
};

struct log_evt {
	uint8_t  type;
	uint8_t  p1;
	uint8_t  p2;
	uint8_t  p3;
	uint16_t extra;
	uint32_t t_ms;
};

K_MSGQ_DEFINE(log_q, sizeof(struct log_evt), 32, 4);

static inline void push_log(uint8_t type, uint8_t p1, uint8_t p2, uint8_t p3, uint16_t extra)
{
	struct log_evt e = {
		.type  = type,
		.p1    = p1,
		.p2    = p2,
		.p3    = p3,
		.extra = extra,
		.t_ms  = k_uptime_get_32(),
	};
	k_msgq_put(&log_q, &e, K_NO_WAIT);
}

static void thread_logger_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	struct log_evt e;

	while (1) {
		k_msgq_get(&log_q, &e, K_FOREVER);

		switch (e.type) {
		case LOG_KIT_A_PHASE:
			printf("[%6u ms] [KIT A - FSM] Chuyen pha: %-4s (%u giay)\n",
			       e.t_ms, phase_to_str(e.p1), e.p2);
			break;
		case LOG_KIT_A_PED_DECISION:
			printf("[%6u ms] [KIT A - PED] Yeu cau #%u -> %s (Dang pha %s)\n",
			       e.t_ms, e.p1,
			       e.p2 ? "CHAP NHAN (Rut ngan XANH)" : "BO QUA",
			       phase_to_str(e.p3));
			break;
		case LOG_KIT_B_RX_STATE:
			printf("[%6u ms] [KIT B - 0x100] Pha: %-4s | Con lai: %2u s | seq=%3u | Y0=%u Y1=%u\n",
			       e.t_ms, phase_to_str(e.p1), e.p2, e.p3,
			       (e.p1 == PHASE_RED || e.p1 == PHASE_YELLOW) ? 1 : 0,
			       (e.p1 == PHASE_GREEN || e.p1 == PHASE_YELLOW) ? 1 : 0);
			break;
		case LOG_KIT_B_PED_SEND:
			printf("[%6u ms] [KIT B - 0x110] k_timer bam nut qua duong! Gui yeu cau #%u\n",
			       e.t_ms, e.p1);
			break;
		case LOG_KIT_B_PED_RESP:
			printf("[%6u ms] [KIT B - 0x111] Ket qua yeu cau #%u tu Kit A: %s\n",
			       e.t_ms, e.p1,
			       e.p2 ? "DUOC CHAP NHAN" : "BI BO QUA");
			break;
		case LOG_KIT_B_FAILSAFE_ON:
			printf("[%6u ms] !!! [FAIL-SAFE] Mat frame 0x100 qua 2s -> VANG NHAP NHAY (500ms/500ms) !!!\n",
			       e.t_ms);
			break;
		case LOG_KIT_B_FAILSAFE_OFF:
			printf("[%6u ms] >>> [RECOVERED] Nhan lai 0x100 -> Thoat FAIL-SAFE, hien thi binh thuong <<<\n",
			       e.t_ms);
			break;
		case LOG_CAN_BUS_STATE:
			printf("[%6u ms] [BUS STATE] %s | TEC=%u, REC=%u\n",
			       e.t_ms, can_state_to_str((enum can_state)e.p1), e.p2, e.p3);
			break;
		case LOG_CAN_TX_ERR:
			printf("[%6u ms] [CAN TX LOI] Khong gui duoc frame 0x%03x (err=%d)\n",
			       e.t_ms, e.extra, -(int)e.p1);
			break;
		case LOG_LOOPBACK_SUSPEND:
			if (e.p1 == 1) {
				printf("[%6u ms] [LOOPBACK TEST] k_thread_suspend(Kit A) trong 5s de kiem tra FAIL-SAFE...\n",
				       e.t_ms);
			} else {
				printf("[%6u ms] [LOOPBACK TEST] k_thread_resume(Kit A) -> Kiem tra phuc hoi!\n",
				       e.t_ms);
			}
			break;
		default:
			break;
		}
	}
}
K_THREAD_DEFINE(logger_tid, 1536, thread_logger_fn, NULL, NULL, NULL, 10, 0, 0);

/*
 * ============================================================================
 * GIÁM SÁT TRẠNG THÁI BUS CAN & CALLBACK TRUYỀN BẤT ĐỒNG BỘ (CHUNG HAI KIT)
 * ============================================================================
 */
static void state_change_cb(const struct device *dev, enum can_state state,
			    struct can_bus_err_cnt err_cnt, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);
	push_log(LOG_CAN_BUS_STATE, (uint8_t)state,
		 (uint8_t)MIN(err_cnt.tx_err_cnt, 255U),
		 (uint8_t)MIN(err_cnt.rx_err_cnt, 255U), 0);
}

static void tx_done_cb(const struct device *dev, int error, void *user_data)
{
	ARG_UNUSED(dev);
	uint16_t can_id = (uint16_t)(uintptr_t)user_data;

	if (error != 0) {
		uint8_t pos_err = (uint8_t)((error < 0) ? (-error) : error);
		push_log(LOG_CAN_TX_ERR, pos_err, 0, 0, can_id);
	}
}

static void send_can_safe(const struct can_frame *frame)
{
	int ret = can_send(can_dev, frame, K_MSEC(100), tx_done_cb,
			   (void *)(uintptr_t)frame->id);
	if (ret != 0) {
		uint8_t pos_err = (uint8_t)((ret < 0) ? (-ret) : ret);
		push_log(LOG_CAN_TX_ERR, pos_err, 0, 0, (uint16_t)frame->id);
	}
}

/*
 * ============================================================================
 * THREAD HEARTBEAT (CHẠY TRÊN CẢ HAI KIT):
 * LED3 (PE4) nháy chu kỳ 1 s (500 ms sáng / 500 ms tắt) báo hệ thống đang sống.
 * ============================================================================
 */
static void thread_heartbeat_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		gpio_pin_set_dt(&led3, 1);
		k_msleep(500);
		gpio_pin_set_dt(&led3, 0);
		k_msleep(500);
	}
}
K_THREAD_DEFINE(hb_tid, 512, thread_heartbeat_fn, NULL, NULL, NULL, 7, 0, 0);

/*
 * ============================================================================
 * PHẦN DÀNH CHO KIT A: BỘ ĐIỀU KHIỂN ĐÈN GIAO THÔNG (CONTROLLER)
 * ============================================================================
 */
#if (NODE_ROLE == ROLE_KIT_A) || (DUAL_ROLE_LOOPBACK == 1)

/* Semaphore đánh thức FSM Kit A ngay khi nhận được yêu cầu 0x110 từ Kit B */
K_SEM_DEFINE(kit_a_ped_sem, 0, 1);
static atomic_t pending_ped_seq = ATOMIC_INIT(0);

static void send_traffic_state(enum traffic_phase phase, uint8_t remaining_sec)
{
	static uint8_t state_seq = 0;
	struct can_frame f = {
		.id    = CAN_ID_TRAFFIC_STATE,
		.dlc   = 3,
		.flags = 0,
	};
	f.data[0] = (uint8_t)phase;
	f.data[1] = remaining_sec;
	f.data[2] = state_seq++;

	send_can_safe(&f);
}

static void send_ped_resp(uint8_t req_seq, uint8_t accepted)
{
	struct can_frame resp = {
		.id    = CAN_ID_PED_RESP,
		.dlc   = 2,
		.flags = 0,
	};
	resp.data[0] = req_seq;
	resp.data[1] = accepted;

	send_can_safe(&resp);
}

/*
 * Máy trạng thái đèn giao thông trên Kit A:
 * - ĐỎ 7s (14 nửa giây) -> XANH 5s (10 nửa giây) -> VÀNG 2s (4 nửa giây).
 * - Phát 0x100 ngay khi đổi pha VÀ đều đặn mỗi 500 ms.
 * - Khi nhận 0x110:
 *   + Nếu đang ĐỎ hoặc VÀNG: trả lời 0x111 (accepted = 0, bỏ qua).
 *   + Nếu đang XANH: trả lời 0x111 (accepted = 1, chấp nhận):
 *     * Nếu đã XANH >= 2s: kết thúc pha XANH ngay lập tức để sang VÀNG.
 *     * Nếu mới XANH < 2s: giữ sáng đủ tối thiểu 2s rồi chuyển sang VÀNG.
 */
static void thread_kit_a_fsm(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	enum traffic_phase phase = PHASE_RED;
	int total_half_sec = 14; /* ĐỎ = 7s = 14 * 500ms */

	while (1) {
		int half_sec_left = total_half_sec;
		uint8_t rem_sec = (uint8_t)((half_sec_left + 1) / 2);

		/* Ghi log và phát ngay frame 0x100 tại thời điểm bắt đầu pha mới */
		push_log(LOG_KIT_A_PHASE, (uint8_t)phase, rem_sec, 0, 0);
		send_traffic_state(phase, rem_sec);

		bool shortened_now = false;

		while (half_sec_left > 0 && !shortened_now) {
			int64_t slot_end = k_uptime_get() + 500;

			while (1) {
				int64_t wait_ms = slot_end - k_uptime_get();
				if (wait_ms <= 0) {
					break;
				}

				if (k_sem_take(&kit_a_ped_sem, K_MSEC((int32_t)wait_ms)) == 0) {
					uint8_t req_seq = (uint8_t)atomic_get(&pending_ped_seq);

					if (phase == PHASE_GREEN) {
						push_log(LOG_KIT_A_PED_DECISION, req_seq, 1, (uint8_t)phase, 0);
						send_ped_resp(req_seq, 1);

						int elapsed_half = total_half_sec - half_sec_left;
						if (elapsed_half >= 4) {
							/* Đã sáng XANH >= 2s -> Chuyển sang VÀNG ngay */
							shortened_now = true;
							break;
						} else {
							/* Chưa đủ 2s tối thiểu -> Chỉ giữ đúng phần còn lại của 2s đầu */
							int min_rem_half = 4 - elapsed_half;
							if (half_sec_left > min_rem_half) {
								half_sec_left = min_rem_half;
							}
						}
					} else {
						/* Đang ĐỎ hoặc VÀNG -> Bỏ qua yêu cầu */
						push_log(LOG_KIT_A_PED_DECISION, req_seq, 0, (uint8_t)phase, 0);
						send_ped_resp(req_seq, 0);
					}
				} else {
					/* Hết 500 ms bình thường */
					break;
				}
			}

			if (shortened_now) {
				break;
			}

			half_sec_left--;
			if (half_sec_left > 0) {
				rem_sec = (uint8_t)((half_sec_left + 1) / 2);
				send_traffic_state(phase, rem_sec);
			}
		}

		/* Chuyển sang pha kế tiếp: ĐỎ (7s) -> XANH (5s) -> VÀNG (2s) */
		if (phase == PHASE_RED) {
			phase = PHASE_GREEN;
			total_half_sec = 10; /* 5s */
		} else if (phase == PHASE_GREEN) {
			phase = PHASE_YELLOW;
			total_half_sec = 4;  /* 2s */
		} else {
			phase = PHASE_RED;
			total_half_sec = 14; /* 7s */
		}
	}
}
K_THREAD_DEFINE(kit_a_fsm_tid, 1024, thread_kit_a_fsm, NULL, NULL, NULL, 5, 0, 0);

#endif /* ROLE_KIT_A || DUAL_ROLE_LOOPBACK */

/*
 * ============================================================================
 * PHẦN DÀNH CHO KIT B: HIỂN THỊ ĐÈN, NÚT QUA ĐƯỜNG k_timer & FAIL-SAFE 2 GIÂY
 * ============================================================================
 */
#if (NODE_ROLE == ROLE_KIT_B) || (DUAL_ROLE_LOOPBACK == 1)

/* Semaphore nhận nhịp 0x100 phục vụ giám sát Fail-Safe 2 giây */
K_SEM_DEFINE(kit_b_alive_sem, 0, 1);
/* Semaphore kích hoạt từ k_timer ISR để thread gửi frame 0x110 */
K_SEM_DEFINE(kit_b_ped_tx_sem, 0, 1);

static atomic_t fail_safe_mode = ATOMIC_INIT(0);
static atomic_t last_known_phase = ATOMIC_INIT(PHASE_RED);

static void apply_light_outputs(uint8_t phase)
{
	if (phase == PHASE_RED) {
		gpio_pin_set_dt(&y0, 1);
		gpio_pin_set_dt(&y1, 0);
	} else if (phase == PHASE_GREEN) {
		gpio_pin_set_dt(&y0, 0);
		gpio_pin_set_dt(&y1, 1);
	} else if (phase == PHASE_YELLOW) {
		gpio_pin_set_dt(&y0, 1);
		gpio_pin_set_dt(&y1, 1);
	}
}

/*
 * k_timer one-shot giả lập nút qua đường ở Kit B:
 * - Lần đầu ở giây 10 (khởi động trong main()), sau đó lặp lại 14s, 8s, 17s.
 */
static const uint32_t ped_intervals_ms[] = {14000, 8000, 17000};
static int ped_interval_idx = 0;

static void ped_button_timer_isr(struct k_timer *timer)
{
	/* Đánh thức thread phát frame 0x110 */
	k_sem_give(&kit_b_ped_tx_sem);

	/* Lên lịch one-shot cho lần bấm kế tiếp (14s -> 8s -> 17s -> lặp lại) */
	k_timer_start(timer, K_MSEC(ped_intervals_ms[ped_interval_idx]), K_NO_WAIT);
	ped_interval_idx = (ped_interval_idx + 1) % ARRAY_SIZE(ped_intervals_ms);
}
K_TIMER_DEFINE(ped_button_timer, ped_button_timer_isr, NULL);

static void thread_kit_b_ped_tx(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	uint8_t req_seq = 1;

	while (1) {
		k_sem_take(&kit_b_ped_tx_sem, K_FOREVER);

		struct can_frame req = {
			.id    = CAN_ID_PED_REQ,
			.dlc   = 1,
			.flags = 0,
		};
		req.data[0] = req_seq;

		push_log(LOG_KIT_B_PED_SEND, req_seq, 0, 0, 0);
		send_can_safe(&req);
		req_seq++;
	}
}
K_THREAD_DEFINE(kit_b_ped_tx_tid, 1024, thread_kit_b_ped_tx, NULL, NULL, NULL, 5, 0, 0);

/*
 * Thread giám sát Fail-Safe trên Kit B dùng Semaphore có timeout:
 * - Bình thường: chờ kit_b_alive_sem với timeout K_SECONDS(2).
 * - Quá 2s không có 0x100: bật chế độ VÀNG NHẤP NHÁY (Y0+Y1 sáng 500ms / tắt 500ms).
 * - Đang nhấp nháy mà kit_b_alive_sem được give (nhận lại 0x100): thoát ngay lập tức!
 */
static void thread_kit_b_failsafe(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		if (atomic_get(&fail_safe_mode) == 0) {
			/* Giám sát timeout 2 giây bằng semaphore */
			if (k_sem_take(&kit_b_alive_sem, K_SECONDS(2)) != 0) {
				atomic_set(&fail_safe_mode, 1);
				push_log(LOG_KIT_B_FAILSAFE_ON, 0, 0, 0, 0);
			}
		} else {
			/* Chế độ VÀNG NHẤP NHÁY: Y0 + Y1 sáng 500 ms / tắt 500 ms */
			gpio_pin_set_dt(&y0, 1);
			gpio_pin_set_dt(&y1, 1);
			if (k_sem_take(&kit_b_alive_sem, K_MSEC(500)) == 0) {
				atomic_set(&fail_safe_mode, 0);
				apply_light_outputs((uint8_t)atomic_get(&last_known_phase));
				push_log(LOG_KIT_B_FAILSAFE_OFF, 0, 0, 0, 0);
				continue;
			}

			gpio_pin_set_dt(&y0, 0);
			gpio_pin_set_dt(&y1, 0);
			if (k_sem_take(&kit_b_alive_sem, K_MSEC(500)) == 0) {
				atomic_set(&fail_safe_mode, 0);
				apply_light_outputs((uint8_t)atomic_get(&last_known_phase));
				push_log(LOG_KIT_B_FAILSAFE_OFF, 0, 0, 0, 0);
				continue;
			}
		}
	}
}
K_THREAD_DEFINE(kit_b_fs_tid, 1024, thread_kit_b_failsafe, NULL, NULL, NULL, 6, 0, 0);

#endif /* ROLE_KIT_B || DUAL_ROLE_LOOPBACK */

/*
 * ============================================================================
 * KIỂM TRA FAIL-SAFE BẰNG k_thread_suspend() KHI CHẠY LOOPBACK 1 KIT:
 * Tạm dừng thread FSM của Kit A trong 5s ở giây thứ 20 rồi resume lại.
 * ============================================================================
 */
#if (DUAL_ROLE_LOOPBACK == 1)
static void thread_loopback_test_fn(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* Chờ 20s đầu chạy bình thường rồi thử nghiệm ngắt liên lạc 5s */
	k_msleep(20000);
	push_log(LOG_LOOPBACK_SUSPEND, 1, 0, 0, 0);
	k_thread_suspend(kit_a_fsm_tid);

	k_msleep(5000);
	push_log(LOG_LOOPBACK_SUSPEND, 0, 0, 0, 0);
	k_thread_resume(kit_a_fsm_tid);
}
K_THREAD_DEFINE(loopback_test_tid, 512, thread_loopback_test_fn, NULL, NULL, NULL, 6, 0, 0);
#endif

/*
 * ============================================================================
 * THREAD NHẬN & PHÂN PHỐI FRAME CAN (RX DISPATCHER):
 * ============================================================================
 */
static void thread_traffic_rx_dispatcher(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct can_frame f;

	while (1) {
		k_msgq_get(&traffic_rx_msgq, &f, K_FOREVER);

		/* 1. Frame 0x100: Trạng thái đèn từ Kit A gửi sang Kit B */
		if (f.id == CAN_ID_TRAFFIC_STATE) {
#if (NODE_ROLE == ROLE_KIT_B) || (DUAL_ROLE_LOOPBACK == 1)
			uint8_t phase         = f.data[0];
			uint8_t remaining_sec = f.data[1];
			uint8_t seq           = f.data[2];

			atomic_set(&last_known_phase, phase);
			if (atomic_get(&fail_safe_mode) == 0) {
				apply_light_outputs(phase);
			}

			/* Đánh thức semaphore giám sát Fail-Safe */
			k_sem_give(&kit_b_alive_sem);

			push_log(LOG_KIT_B_RX_STATE, phase, remaining_sec, seq, 0);
#endif
		}
		/* 2. Frame 0x110: Yêu cầu qua đường từ Kit B gửi sang Kit A */
		else if (f.id == CAN_ID_PED_REQ) {
#if (NODE_ROLE == ROLE_KIT_A) || (DUAL_ROLE_LOOPBACK == 1)
			atomic_set(&pending_ped_seq, f.data[0]);
			k_sem_give(&kit_a_ped_sem);
#endif
		}
		/* 3. Frame 0x111: Phản hồi kết quả xin qua đường từ Kit A về Kit B */
		else if (f.id == CAN_ID_PED_RESP) {
#if (NODE_ROLE == ROLE_KIT_B) || (DUAL_ROLE_LOOPBACK == 1)
			push_log(LOG_KIT_B_PED_RESP, f.data[0], f.data[1], 0, 0);
#endif
		}
	}
}
K_THREAD_DEFINE(traffic_rx_tid, 1024, thread_traffic_rx_dispatcher, NULL, NULL, NULL, 4, 0, 0);

int main(void)
{
	gpio_pin_configure_dt(&led3, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&y0, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&y1, GPIO_OUTPUT_INACTIVE);

	printf("\n=======================================================\n");
	printf("BKIT ARM4 - Lab 3 - Bai 5: Den Giao Thong Phan Tan CAN\n");
	printf("Vai tro: %s | Che do: %s\n",
	       DUAL_ROLE_LOOPBACK ? "Dual Role (Kit A + Kit B tren 1 Kit)" :
	       (NODE_ROLE == ROLE_KIT_A ? "KIT A (Controller)" : "KIT B (Display)"),
	       DUAL_ROLE_LOOPBACK ? "CAN_MODE_LOOPBACK" : "CAN_MODE_NORMAL (Bus That)");
	printf("=======================================================\n");

	if (!device_is_ready(can_dev)) {
		printf("Loi: Thiet bi CAN chua san sang!\n");
		return 0;
	}

	/* 1. Thiết lập chế độ hoạt động (khi CAN đang dừng) */
	int ret = can_set_mode(can_dev, DUAL_ROLE_LOOPBACK ? CAN_MODE_LOOPBACK : CAN_MODE_NORMAL);
	if (ret != 0) {
		printf("Loi can_set_mode: %d\n", ret);
		return 0;
	}

	/* 2. Đăng ký callback giám sát trạng thái bus trên cả hai kit */
	can_set_state_change_callback(can_dev, state_change_cb, NULL);

	/* 3. Cài đặt bộ lọc phần cứng theo đúng vai trò */
#if (NODE_ROLE == ROLE_KIT_A) || (DUAL_ROLE_LOOPBACK == 1)
	const struct can_filter f_ped_req = {
		.id    = CAN_ID_PED_REQ,
		.mask  = CAN_STD_ID_MASK,
		.flags = 0,
	};
	if (can_add_rx_filter_msgq(can_dev, &traffic_rx_msgq, &f_ped_req) < 0) {
		printf("Loi dang ky bo loc 0x110!\n");
		return 0;
	}
#endif

#if (NODE_ROLE == ROLE_KIT_B) || (DUAL_ROLE_LOOPBACK == 1)
	const struct can_filter f_state = {
		.id    = CAN_ID_TRAFFIC_STATE,
		.mask  = CAN_STD_ID_MASK,
		.flags = 0,
	};
	const struct can_filter f_ped_resp = {
		.id    = CAN_ID_PED_RESP,
		.mask  = CAN_STD_ID_MASK,
		.flags = 0,
	};
	if (can_add_rx_filter_msgq(can_dev, &traffic_rx_msgq, &f_state) < 0 ||
	    can_add_rx_filter_msgq(can_dev, &traffic_rx_msgq, &f_ped_resp) < 0) {
		printf("Loi dang ky bo loc 0x100 / 0x111!\n");
		return 0;
	}
#endif

	/* 4. Khởi động bộ điều khiển CAN */
	ret = can_start(can_dev);
	if (ret != 0) {
		printf("Loi can_start: %d\n", ret);
		return 0;
	}
	printf("CAN Controller da khoi dong thanh cong!\n\n");

#if (NODE_ROLE == ROLE_KIT_B) || (DUAL_ROLE_LOOPBACK == 1)
	/* Khởi động k_timer one-shot giả lập nút qua đường: lần đầu ở giây 10 */
	ped_interval_idx = 0;
	k_timer_start(&ped_button_timer, K_SECONDS(10), K_NO_WAIT);
#endif

	return 0;
}
