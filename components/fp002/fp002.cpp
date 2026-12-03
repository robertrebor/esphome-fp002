#include "fp002.h"
#include "esphome/core/log.h"
#include <cinttypes>
#include <cstring>

namespace esphome {
namespace fp002 {

static const char *const TAG = "fp002";

void Fp002Component::setup() {
  // The module takes ~250ms to boot and then sends an unsolicited NOTE
  // (NID_READY) once it is able to accept commands - nothing to send here.
  ESP_LOGCONFIG(TAG, "Setting up FP002, waiting for module ready notification...");
#ifdef USE_BINARY_SENSOR
  if (this->module_ready_binary_sensor_ != nullptr)
    this->module_ready_binary_sensor_->publish_state(false);
#endif
  this->publish_enroll_status_("Idle", 0);
}

void Fp002Component::loop() {
  // Drop a half-received frame if the rest never came (lost bytes, noise). Only
  // checked when nothing is waiting in the UART buffer, so a slow loop() doesn't
  // cut a frame whose bytes are already there.
  if (this->state_ != ParseState::WAIT_SYNC1 && !this->available() &&
      millis() - this->last_byte_ms_ > FRAME_BYTE_TIMEOUT_MS) {
    ESP_LOGW(TAG, "Incomplete frame (no bytes for %" PRIu32 " ms) - dropping it", FRAME_BYTE_TIMEOUT_MS);
    this->state_ = ParseState::WAIT_SYNC1;
  }

  while (this->available()) {
    uint8_t c;
    if (!this->read_byte(&c))
      break;
    this->last_byte_ms_ = millis();

    switch (this->state_) {
      case ParseState::WAIT_SYNC1:
        if (c == FP002_SYNC1)
          this->state_ = ParseState::WAIT_SYNC2;
        break;

      case ParseState::WAIT_SYNC2:
        if (c == FP002_SYNC2) {
          this->state_ = ParseState::WAIT_MSGID;
        } else if (c != FP002_SYNC1) {
          this->state_ = ParseState::WAIT_SYNC1;
        }
        break;

      case ParseState::WAIT_MSGID:
        this->frame_msg_id_ = c;
        this->state_ = ParseState::WAIT_SIZE_H;
        break;

      case ParseState::WAIT_SIZE_H:
        this->data_size_ = static_cast<uint16_t>(c) << 8;
        this->state_ = ParseState::WAIT_SIZE_L;
        break;

      case ParseState::WAIT_SIZE_L:
        this->data_size_ |= c;
        if (this->data_size_ > MAX_FRAME_DATA) {
          ESP_LOGW(TAG, "Frame length %u is too long - not a valid frame, dropping it", this->data_size_);
          this->state_ = ParseState::WAIT_SYNC1;
          break;
        }
        this->data_buf_.clear();
        this->data_buf_.reserve(this->data_size_);
        this->state_ = this->data_size_ > 0 ? ParseState::WAIT_DATA : ParseState::WAIT_CHECKSUM;
        break;

      case ParseState::WAIT_DATA:
        this->data_buf_.push_back(c);
        if (this->data_buf_.size() >= this->data_size_)
          this->state_ = ParseState::WAIT_CHECKSUM;
        break;

      case ParseState::WAIT_CHECKSUM: {
        // Checksum = XOR of everything after the sync word (msg id, size hi/lo, data)
        uint8_t expected = this->frame_msg_id_;
        expected ^= static_cast<uint8_t>(this->data_size_ >> 8);
        expected ^= static_cast<uint8_t>(this->data_size_ & 0xFF);
        for (uint8_t b : this->data_buf_)
          expected ^= b;

        if (expected == c) {
          this->handle_frame_();
        } else {
          ESP_LOGW(TAG, "Checksum mismatch (got 0x%02X, expected 0x%02X) - dropping frame", c, expected);
        }
        this->state_ = ParseState::WAIT_SYNC1;
        break;
      }
    }
  }

  // Watchdog: if a command was sent but never got a REPLY, don't get stuck forever.
  if (this->pending_cmd_ != Fp002PendingCmd::NONE &&
      millis() - this->command_started_ms_ > this->command_timeout_ms_) {
    uint8_t timed_out_mid = this->pending_reply_mid_;
    ESP_LOGW(TAG, "Timed out waiting for a reply to command 0x%02X, giving up on it", timed_out_mid);
    this->pending_cmd_ = Fp002PendingCmd::NONE;
    this->last_command_done_ms_ = millis();
    if (this->ready_ && ++this->missed_replies_ >= MAX_MISSED_REPLIES)
      this->mark_not_ready_();
    // An enroll (single-frame or one step of an interactive enroll) that never got
    // a reply would otherwise leave interactive_enroll_active_ stuck true forever,
    // blocking auto_verify indefinitely - make sure it's reported as a failure.
    if (timed_out_mid == MID_ENROLL || timed_out_mid == MID_ENROLL_SINGLE) {
      this->interactive_enroll_active_ = false;
      this->set_led_steady_(LED_NONE);  // enroll ended -> LED off
      this->publish_enroll_status_("Failed: no reply from module", 0);
      this->publish_event_("Enroll of '" + this->pending_enroll_name_ + "' failed: no reply from module");
      this->enroll_failed_callback_.call(MR_FAILED4_TIMEOUT);
    }
    // Same for a single-user delete: report it instead of failing silently.
    if (timed_out_mid == MID_DELUSER_FACE || timed_out_mid == MID_DELUSER_PALM) {
      this->publish_event_("Delete of user ID " + std::to_string(this->pending_delete_user_id_) +
                           " failed: no reply from module");
      this->delete_failed_callback_.call(this->pending_delete_user_id_, MR_FAILED4_TIMEOUT);
    }
  }

  // Ready probe: covers an ESP32-only restart (OTA etc.) where the still powered
  // module never sends NID_READY again.
  if (!this->ready_ && this->pending_cmd_ == Fp002PendingCmd::NONE &&
      millis() - this->last_ready_probe_ms_ > READY_PROBE_INTERVAL_MS) {
    this->last_ready_probe_ms_ = millis();
    ESP_LOGD(TAG, "No NID_READY seen yet, probing module with MID_GETSTATUS");
    this->send_command_(MID_GETSTATUS, {}, Fp002PendingCmd::GET_STATUS, 1000);
  }

  // Keep-alive: nothing heard from the module for a while (idle) - check it's
  // still there, so module_ready goes off when it's unplugged or hangs.
  if (this->ready_ && this->pending_cmd_ == Fp002PendingCmd::NONE && !this->queued_.active &&
      !this->interactive_enroll_active_ && !this->led_blink_active_ &&
      millis() - this->last_frame_ms_ > KEEPALIVE_MS &&
      millis() - this->last_ready_probe_ms_ > READY_PROBE_INTERVAL_MS) {
    this->last_ready_probe_ms_ = millis();
    ESP_LOGD(TAG, "Nothing heard from the module for a while, checking it with MID_GETSTATUS");
    this->send_command_(MID_GETSTATUS, {}, Fp002PendingCmd::GET_STATUS, 1000);
  }

  // Send a command that was queued while another one was in flight.
  if (this->queued_.active && this->pending_cmd_ == Fp002PendingCmd::NONE && this->led_idle_()) {
    QueuedCommand q = std::move(this->queued_);
    this->queued_ = QueuedCommand{};
    ESP_LOGD(TAG, "Sending queued command 0x%02X", q.mid);
    this->send_command_(q.mid, q.data, q.kind, q.timeout_ms);
  }

  // Unconfirmed two-step "delete all" expires on its own.
  if (this->delete_all_armed_ms_ != 0 && millis() - this->delete_all_armed_ms_ >= DELETE_ALL_ARM_MS) {
    this->delete_all_armed_ms_ = 0;
    ESP_LOGI(TAG, "Delete all not confirmed in time, cancelled");
    this->publish_event_("Delete all cancelled: not confirmed in time");
  }

  this->update_led_blinks_();

  // Interactive enroll step sequencer: once any LED feedback for the previous
  // direction has finished playing and nothing else is in flight, send the next
  // direction. (The first direction is sent directly from enroll_user().)
  if (this->interactive_enroll_active_ && !this->led_blink_active_ &&
      this->pending_cmd_ == Fp002PendingCmd::NONE && !this->queued_.active) {
    this->send_enroll_step_();
  }

  // Auto-verify loop: as soon as the module is ready and idle (no enroll/delete/list
  // request in flight), (re)start listening for a face/palm.
  if (this->auto_verify_ && this->ready_ && this->pending_cmd_ == Fp002PendingCmd::NONE &&
      !this->interactive_enroll_active_ && !this->queued_.active && millis() - this->last_command_done_ms_ > this->cooldown_ms_) {
    this->start_verify();
  }
}

void Fp002Component::dump_config() {
  ESP_LOGCONFIG(TAG, "FP002 Facial/Palm Vein Recognition Module:");
  ESP_LOGCONFIG(TAG, "  Auto verify: %s", YESNO(this->auto_verify_));
  ESP_LOGCONFIG(TAG, "  Verify timeout: %us", this->verify_timeout_);
  ESP_LOGCONFIG(TAG, "  Enroll timeout: %us", this->enroll_timeout_);
  ESP_LOGCONFIG(TAG, "  Cooldown between attempts: %" PRIu32 "ms", this->cooldown_ms_);
  ESP_LOGCONFIG(TAG, "  Recognition LED: %s", YESNO(this->recognition_led_));
#ifdef USE_BINARY_SENSOR
  LOG_BINARY_SENSOR("  ", "Face Recognized", this->face_recognized_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Module Ready", this->module_ready_binary_sensor_);
  LOG_BINARY_SENSOR("  ", "Recognized User Is Admin", this->recognized_user_admin_binary_sensor_);
#endif
#ifdef USE_TEXT_SENSOR
  LOG_TEXT_SENSOR("  ", "Recognized User Name", this->recognized_user_name_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Registered User Ids", this->registered_user_ids_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Registered Palm User Ids", this->registered_palm_user_ids_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Enroll Status", this->enroll_status_text_sensor_);
  LOG_TEXT_SENSOR("  ", "Last Event", this->last_event_text_sensor_);
#endif
#ifdef USE_SENSOR
  LOG_SENSOR("  ", "Recognized User Id", this->recognized_user_id_sensor_);
  LOG_SENSOR("  ", "Registered User Count", this->registered_user_count_sensor_);
  LOG_SENSOR("  ", "Registered Palm User Count", this->registered_palm_user_count_sensor_);
  LOG_SENSOR("  ", "Enroll Progress", this->enroll_progress_sensor_);
#endif
}

void Fp002Component::append_name_(std::vector<uint8_t> &out, const std::string &name) {
  char buf[32];
  memset(buf, 0, sizeof(buf));
  strncpy(buf, name.c_str(), sizeof(buf) - 1);
  out.insert(out.end(), buf, buf + sizeof(buf));
}

void Fp002Component::write_frame_(uint8_t mid, const std::vector<uint8_t> &data) {
  uint16_t size = data.size();
  uint8_t checksum = mid;
  checksum ^= static_cast<uint8_t>(size >> 8);
  checksum ^= static_cast<uint8_t>(size & 0xFF);
  for (uint8_t b : data)
    checksum ^= b;

  this->write_byte(FP002_SYNC1);
  this->write_byte(FP002_SYNC2);
  this->write_byte(mid);
  this->write_byte(static_cast<uint8_t>(size >> 8));
  this->write_byte(static_cast<uint8_t>(size & 0xFF));
  if (!data.empty())
    this->write_array(data.data(), data.size());
  this->write_byte(checksum);
}

bool Fp002Component::send_command_(uint8_t mid, const std::vector<uint8_t> &data, Fp002PendingCmd kind,
                                    uint32_t timeout_ms) {
  if (this->pending_cmd_ != Fp002PendingCmd::NONE) {
    // The background auto-verify is simply re-armed later - never queue it.
    if (kind == Fp002PendingCmd::VERIFY) {
      ESP_LOGV(TAG, "Module is busy (command 0x%02X in flight), skipping verify", this->pending_reply_mid_);
      return false;
    }
    if (this->queued_.active) {
      ESP_LOGW(TAG, "Module is busy (command 0x%02X in flight, 0x%02X queued), ignoring new command 0x%02X",
                this->pending_reply_mid_, this->queued_.mid, mid);
      return false;
    }
    this->queued_.active = true;
    this->queued_.mid = mid;
    this->queued_.data = data;
    this->queued_.kind = kind;
    this->queued_.timeout_ms = timeout_ms;
    if (this->pending_cmd_ == Fp002PendingCmd::VERIFY) {
      ESP_LOGD(TAG, "Aborting background verify to run command 0x%02X", mid);
      this->abort_verify_();
    } else {
      ESP_LOGD(TAG, "Command 0x%02X in flight, queued command 0x%02X", this->pending_reply_mid_, mid);
    }
    return true;
  }
  if (!this->ready_ && mid != MID_RESET && mid != MID_GETSTATUS) {
    ESP_LOGW(TAG, "Module is not ready yet, ignoring command 0x%02X", mid);
    return false;
  }
  if (!this->led_idle_()) {
    // An LED frame was just written - don't put the command right behind it,
    // queue it until the module acknowledged the LED frame (sent from loop()).
    if (kind == Fp002PendingCmd::VERIFY)
      return false;  // the background verify is simply re-armed later
    if (this->queued_.active) {
      ESP_LOGW(TAG, "LED write pending and 0x%02X already queued, ignoring new command 0x%02X", this->queued_.mid,
               mid);
      return false;
    }
    this->queued_.active = true;
    this->queued_.mid = mid;
    this->queued_.data = data;
    this->queued_.kind = kind;
    this->queued_.timeout_ms = timeout_ms;
    ESP_LOGV(TAG, "Waiting for LED acknowledgement before command 0x%02X", mid);
    return true;
  }

  this->write_frame_(mid, data);

  this->pending_cmd_ = kind;
  this->pending_reply_mid_ = mid;
  this->command_started_ms_ = millis();
  this->command_timeout_ms_ = timeout_ms;
  return true;
}

void Fp002Component::abort_verify_() {
  // MID_RESET cancels the running verify (manual 4.3.1); the queued command is
  // sent from loop() once the RESET reply (or the watchdog) clears pending_cmd_.
  this->write_frame_(MID_RESET, {});
  this->pending_cmd_ = Fp002PendingCmd::RESET;
  this->pending_reply_mid_ = MID_RESET;
  this->command_started_ms_ = millis();
  this->command_timeout_ms_ = 1000;
}

void Fp002Component::send_led_(uint8_t color, bool on) {
  // Module's switch bit is inverted versus what you'd expect: 0x00 = on, 0x01 = off.
  std::vector<uint8_t> data = {color, static_cast<uint8_t>(on ? 0x00 : 0x01)};
  this->write_frame_(MID_LED_CONTROL, data);
  this->led_acks_pending_++;
  this->last_led_write_ms_ = millis();
}

void Fp002Component::start_led_blinks_(uint8_t color, uint8_t count) {
  if (count == 0)
    return;
  // The blink replaces the steady color for its duration (restored at the end).
  if (this->led_lit_steady_ != LED_NONE) {
    this->send_led_(this->led_lit_steady_, false);
    this->led_lit_steady_ = LED_NONE;
  }
  this->led_blink_color_ = color;
  this->led_blinks_target_ = count;
  this->led_blinks_done_ = 0;
  this->led_blink_active_ = true;
  this->led_on_now_ = true;
  this->send_led_(color, true);
  this->led_next_toggle_ms_ = millis() + LED_BLINK_ON_MS;
}

void Fp002Component::update_led_blinks_() {
  if (!this->led_blink_active_)
    return;
  if (static_cast<int32_t>(millis() - this->led_next_toggle_ms_) < 0)  // wrap-safe
    return;

  if (this->led_on_now_) {
    this->send_led_(this->led_blink_color_, false);
    this->led_on_now_ = false;
    this->led_blinks_done_++;
    if (this->led_blinks_done_ >= this->led_blinks_target_) {
      this->led_blink_active_ = false;
      // Back to the steady color, if any (e.g. red while an enroll waits).
      if (this->led_steady_ != LED_NONE) {
        this->send_led_(this->led_steady_, true);
        this->led_lit_steady_ = this->led_steady_;
      }
      return;
    }
    this->led_next_toggle_ms_ = millis() + LED_BLINK_OFF_MS;
  } else {
    this->send_led_(this->led_blink_color_, true);
    this->led_on_now_ = true;
    this->led_next_toggle_ms_ = millis() + LED_BLINK_ON_MS;
  }
}

bool Fp002Component::reply_matches_(uint8_t mid) const {
  return this->pending_cmd_ != Fp002PendingCmd::NONE && this->pending_reply_mid_ == mid;
}

bool Fp002Component::led_idle_() {
  if (this->led_acks_pending_ == 0)
    return true;
  if (millis() - this->last_led_write_ms_ > LED_ACK_TIMEOUT_MS) {
    // No acknowledgement came (or it got lost) - don't wait forever.
    this->led_acks_pending_ = 0;
    return true;
  }
  return false;
}

void Fp002Component::set_led_steady_(uint8_t color) {
  if (this->led_blink_active_) {
    // Cancel the running blink so its frames don't overlap the next command.
    if (this->led_on_now_)
      this->send_led_(this->led_blink_color_, false);
    this->led_blink_active_ = false;
    this->led_on_now_ = false;
  }
  this->led_steady_ = color;
  if (this->led_lit_steady_ == color)
    return;
  if (this->led_lit_steady_ != LED_NONE)
    this->send_led_(this->led_lit_steady_, false);
  if (color != LED_NONE)
    this->send_led_(color, true);
  this->led_lit_steady_ = color;
}

void Fp002Component::start_verify() {
  // Don't start a verify under a running LED blink: the blink frames would hit
  // the module while it's verifying. The caller (auto_verify loop, presence
  // sensor interval) simply tries again later.
  if (this->led_blink_active_) {
    ESP_LOGV(TAG, "LED feedback still running, skipping verify");
    return;
  }
  std::vector<uint8_t> data = {0x00, this->verify_timeout_};  // pd_rightaway (deprecated), timeout
  ESP_LOGV(TAG, "Sending MID_VERIFY (timeout=%us)", this->verify_timeout_);
  if (this->send_command_(MID_VERIFY, data, Fp002PendingCmd::VERIFY,
                          (static_cast<uint32_t>(this->verify_timeout_) + 5) * 1000UL))
    this->verify_face_seen_ = false;
}

void Fp002Component::enroll_user(const std::string &user_name, bool admin, bool palm_vein, bool quick,
                                  uint8_t timeout) {
  // Guard: the module has to be up, otherwise an interactive enroll would sit
  // retrying its first step forever (and a single-frame one would just be dropped).
  if (!this->ready_) {
    ESP_LOGW(TAG, "Module is not ready, cannot enroll '%s'", user_name.c_str());
    this->publish_enroll_status_(std::string("Failed: ") + result_name_(MR_HOST_NOT_READY), 0);
    this->publish_event_("Enroll of '" + user_name + "' failed: " + result_name_(MR_HOST_NOT_READY));
    this->enroll_failed_callback_.call(MR_HOST_NOT_READY);
    return;
  }
  // Guard: one enroll at a time - a second press while one is running would
  // otherwise restart the direction sequence / overwrite the pending name.
  if (this->interactive_enroll_active_ || this->pending_cmd_ == Fp002PendingCmd::ENROLL ||
      (this->queued_.active && this->queued_.kind == Fp002PendingCmd::ENROLL)) {
    ESP_LOGW(TAG, "An enroll is already in progress, ignoring enroll of '%s'", user_name.c_str());
    this->publish_event_("Enroll of '" + user_name + "' ignored: another enroll is in progress");
    return;
  }
  uint8_t use_timeout = timeout > 0 ? timeout : this->enroll_timeout_;
  this->pending_enroll_name_ = user_name;
  this->pending_enroll_admin_ = admin;

  // Palm vein has no interactive mode in the manual - it's always single-frame.
  // `quick` opts a face enroll into single-frame too.
  if (palm_vein || quick) {
    std::vector<uint8_t> data;
    data.push_back(admin ? 1 : 0);
    append_name_(data, user_name);
    data.push_back(palm_vein ? 0xFD : 0x00);
    data.push_back(use_timeout);

    ESP_LOGI(TAG, "Enrolling new %s user '%s' single-frame (admin=%s, timeout=%us)",
              palm_vein ? "palm-vein" : "face", user_name.c_str(), admin ? "yes" : "no", use_timeout);

    this->publish_enroll_status_(palm_vein ? "Waiting for palm" : "Waiting for face (single photo)", 0);
    this->set_led_steady_(FP002_LED_RED);  // red = waiting for the face/palm
    this->send_command_(MID_ENROLL_SINGLE, data, Fp002PendingCmd::ENROLL,
                         (static_cast<uint32_t>(use_timeout) + 5) * 1000UL);
    return;
  }

  // Interactive 5-direction enroll (the new default for face users): one
  // MID_ENROLL command per direction, each waiting for its own REPLY. The LED is
  // steady red while waiting for the face, blinks green after each captured
  // direction (then back to red) and goes off when the enroll ends.
  ESP_LOGI(TAG, "Enrolling new face user '%s' interactively (admin=%s, %us/direction)", user_name.c_str(),
            admin ? "yes" : "no", use_timeout);
  this->set_led_steady_(FP002_LED_RED);
  this->interactive_enroll_active_ = true;
  this->enroll_direction_index_ = 0;
  this->enroll_step_timeout_s_ = use_timeout;
  this->send_enroll_step_();
}

void Fp002Component::send_enroll_step_() {
  static const uint8_t DIRECTIONS[NUM_ENROLL_DIRECTIONS] = {
      FACE_DIRECTION_MIDDLE, FACE_DIRECTION_RIGHT, FACE_DIRECTION_LEFT, FACE_DIRECTION_DOWN, FACE_DIRECTION_UP,
  };
  static const char *const DIRECTION_NAMES[NUM_ENROLL_DIRECTIONS] = {"center", "right", "left", "down", "up"};

  if (this->enroll_direction_index_ >= NUM_ENROLL_DIRECTIONS) {
    // Shouldn't happen (the 5th successful REPLY carries a real user id and
    // clears interactive_enroll_active_), but don't loop forever if it does.
    ESP_LOGW(TAG, "Interactive enroll ran past 5 directions without finishing, aborting");
    this->interactive_enroll_active_ = false;
    this->set_led_steady_(LED_NONE);
    this->publish_enroll_status_("Failed: enroll did not finish", 0);
    this->enroll_failed_callback_.call(MR_FAILED4_TIMEOUT);
    return;
  }

  uint8_t direction = DIRECTIONS[this->enroll_direction_index_];
  std::vector<uint8_t> data;
  data.push_back(this->pending_enroll_admin_ ? 1 : 0);
  append_name_(data, this->pending_enroll_name_);
  data.push_back(direction);
  data.push_back(this->enroll_step_timeout_s_);

  ESP_LOGD(TAG, "Interactive enroll: capture direction %u/5 (%s)", this->enroll_direction_index_ + 1,
            DIRECTION_NAMES[this->enroll_direction_index_]);
  this->publish_enroll_status_(std::string("Step ") + std::to_string(this->enroll_direction_index_ + 1) +
                                   "/5: face " + DIRECTION_NAMES[this->enroll_direction_index_],
                               this->enroll_direction_index_);
  this->send_command_(MID_ENROLL, data, Fp002PendingCmd::ENROLL,
                       (static_cast<uint32_t>(this->enroll_step_timeout_s_) + 5) * 1000UL);
}

void Fp002Component::delete_user(uint16_t user_id, bool palm_vein) {
  // Without the module the command would just be refused in send_command_() with a
  // log line only - report it where the UI/HA can see it.
  if (!this->ready_) {
    ESP_LOGW(TAG, "Module is not ready, cannot delete user id %u", user_id);
    this->publish_event_("Delete of user ID " + std::to_string(user_id) + " failed: " +
                         result_name_(MR_HOST_NOT_READY));
    this->delete_failed_callback_.call(user_id, MR_HOST_NOT_READY);
    return;
  }
  uint8_t mid = palm_vein ? MID_DELUSER_PALM : MID_DELUSER_FACE;
  std::vector<uint8_t> data = {
      static_cast<uint8_t>(user_id >> 8),
      static_cast<uint8_t>(user_id & 0xFF),
      static_cast<uint8_t>(palm_vein ? 1 : 0),
  };
  ESP_LOGI(TAG, "Deleting %s user id %u", palm_vein ? "palm-vein" : "face", user_id);
  this->pending_delete_user_id_ = user_id;
  this->pending_delete_is_palm_ = palm_vein;
  this->send_command_(mid, data, Fp002PendingCmd::DELETE_USER, 5000);  // manual 4.3.9: wait up to 5 s
}

void Fp002Component::delete_all_users(uint8_t type) {
  if (!this->ready_) {
    ESP_LOGW(TAG, "Module is not ready, cannot delete %s", delete_type_name_(type));
    this->publish_event_(std::string("Bulk delete failed: ") + result_name_(MR_HOST_NOT_READY));
    this->delete_failed_callback_.call(0, MR_HOST_NOT_READY);
    return;
  }
  ESP_LOGI(TAG, "Deleting users (type=%u: 0=all,1=face,2=palm,3=general)", type);
  this->pending_delete_all_type_ = type;
  std::vector<uint8_t> data = {type, 0, 0, 0, 0};
  this->send_command_(MID_DELALL, data, Fp002PendingCmd::DELETE_ALL, 3000);
}

void Fp002Component::request_delete_all_users(uint8_t type) {
  if (type > 3)
    type = 0;
  uint32_t now = millis();
  if (this->delete_all_armed_ms_ != 0 && now - this->delete_all_armed_ms_ < DELETE_ALL_ARM_MS &&
      this->delete_all_armed_type_ == type) {
    this->delete_all_armed_ms_ = 0;
    ESP_LOGI(TAG, "Delete all confirmed");
    this->delete_all_users(type);
    return;
  }
  this->delete_all_armed_ms_ = now != 0 ? now : 1;
  this->delete_all_armed_type_ = type;
  ESP_LOGW(TAG, "Delete of %s armed - request again within %" PRIu32 " s to confirm", delete_type_name_(type),
           DELETE_ALL_ARM_MS / 1000);
  this->publish_event_(std::string("Delete all armed (") + delete_type_name_(type) + "): press again within " +
                       std::to_string(DELETE_ALL_ARM_MS / 1000) + " s to confirm");
}

const char *Fp002Component::delete_type_name_(uint8_t type) {
  static const char *const NAMES[] = {"all users", "all face users", "all palm-vein users", "all general users",
                                      "a range of users"};
  return NAMES[type <= 4 ? type : 0];
}

void Fp002Component::delete_user_range(uint16_t begin_id, uint16_t end_id) {
  if (!this->ready_) {
    ESP_LOGW(TAG, "Module is not ready, cannot delete users %u-%u", begin_id, end_id);
    this->publish_event_(std::string("Bulk delete failed: ") + result_name_(MR_HOST_NOT_READY));
    this->delete_failed_callback_.call(0, MR_HOST_NOT_READY);
    return;
  }
  ESP_LOGI(TAG, "Deleting users in range [%u, %u]", begin_id, end_id);
  this->pending_delete_all_type_ = 4;
  std::vector<uint8_t> data = {
      4,  // type = 4: range delete
      static_cast<uint8_t>(begin_id >> 8),
      static_cast<uint8_t>(begin_id & 0xFF),
      static_cast<uint8_t>(end_id >> 8),
      static_cast<uint8_t>(end_id & 0xFF),
  };
  this->send_command_(MID_DELALL, data, Fp002PendingCmd::DELETE_ALL, 3000);
}

void Fp002Component::refresh_user_list(bool palm_vein) {
  std::vector<uint8_t> data = {static_cast<uint8_t>(palm_vein ? 2 : 1)};  // short bitmap format
  ESP_LOGD(TAG, "Requesting registered %s user list", palm_vein ? "palm-vein" : "face");
  // The reply doesn't say which list it is, so the kind of the in-flight command does.
  this->send_command_(MID_GET_ALL_USERID, data,
                      palm_vein ? Fp002PendingCmd::REFRESH_PALM_LIST : Fp002PendingCmd::REFRESH_LIST, 3000);
}

bool Fp002Component::palm_list_wanted_() const {
  bool wanted = false;
#ifdef USE_TEXT_SENSOR
  wanted |= this->registered_palm_user_ids_text_sensor_ != nullptr;
#endif
#ifdef USE_SENSOR
  wanted |= this->registered_palm_user_count_sensor_ != nullptr;
#endif
  return wanted;
}

void Fp002Component::reset_module() {
  ESP_LOGD(TAG, "Sending MID_RESET");
  this->pending_cmd_ = Fp002PendingCmd::NONE;  // abandon whatever we were waiting on
  this->queued_ = QueuedCommand{};
  this->send_command_(MID_RESET, {}, Fp002PendingCmd::RESET, 2000);
}

void Fp002Component::publish_event_(const std::string &event) {
  ESP_LOGD(TAG, "Event: %s", event.c_str());
#ifdef USE_TEXT_SENSOR
  if (this->last_event_text_sensor_ != nullptr)
    this->last_event_text_sensor_->publish_state(event);
#endif
}

void Fp002Component::publish_enroll_status_(const std::string &status, int progress) {
#ifdef USE_TEXT_SENSOR
  if (this->enroll_status_text_sensor_ != nullptr)
    this->enroll_status_text_sensor_->publish_state(status);
#endif
#ifdef USE_SENSOR
  if (progress >= 0 && this->enroll_progress_sensor_ != nullptr)
    this->enroll_progress_sensor_->publish_state(progress);
#endif
}

const char *Fp002Component::result_name_(uint8_t result) {
  switch (result) {
    case 0x00:
      return "success";
    case 0x01:
      return "rejected by module";
    case 0x02:
      return "aborted";
    case 0x04:
      return "camera failed";
    case 0x05:
      return "unknown error";
    case 0x06:
      return "invalid parameter";
    case 0x07:
      return "out of memory";
    case 0x08:
      return "unknown user";
    case 0x09:
      return "user limit reached";
    case 0x0A:
      return "face already enrolled";
    case 0x0C:
      return "liveness check failed";
    case 0x0D:
      return "timeout";
    case 0xEF:
      return "palm not recognized";
    case 0xF1:
      return "palm already enrolled";
    case 0xFE:
      return "module not ready";
    default:
      return "error";
  }
}

void Fp002Component::handle_frame_() {
  // Any valid frame means the module is alive.
  this->missed_replies_ = 0;
  this->last_frame_ms_ = millis();
  if (this->frame_msg_id_ == FP002_FRAME_REPLY) {
    if (this->data_buf_.size() < 2) {
      ESP_LOGW(TAG, "REPLY frame too short (%u bytes)", (unsigned) this->data_buf_.size());
      return;
    }
    uint8_t mid = this->data_buf_[0];
    uint8_t result = this->data_buf_[1];
    this->handle_reply_(mid, result, this->data_buf_.data() + 2, this->data_buf_.size() - 2);
  } else if (this->frame_msg_id_ == FP002_FRAME_NOTE) {
    if (this->data_buf_.empty()) {
      ESP_LOGW(TAG, "NOTE frame too short");
      return;
    }
    uint8_t nid = this->data_buf_[0];
    this->handle_note_(nid, this->data_buf_.data() + 1, this->data_buf_.size() - 1);
  } else {
    ESP_LOGW(TAG, "Unknown top-level frame id 0x%02X", this->frame_msg_id_);
  }
}

void Fp002Component::mark_ready_() {
  bool was_ready = this->ready_;
  this->ready_ = true;
#ifdef USE_BINARY_SENSOR
  if (this->module_ready_binary_sensor_ != nullptr)
    this->module_ready_binary_sensor_->publish_state(true);
#endif
  // A second NID_READY after we were already ready means the module itself rebooted.
  this->publish_event_(was_ready ? "Module restarted" : "Module ready");
  this->last_command_done_ms_ = millis();
  this->ready_callback_.call();
  this->refresh_user_list(false);  // populate the registered-user list right away
}

void Fp002Component::mark_not_ready_() {
  ESP_LOGW(TAG, "FP002 module stopped answering (%u commands without a reply) - marking it not ready",
           MAX_MISSED_REPLIES);
  this->ready_ = false;
  this->missed_replies_ = 0;
  this->last_ready_probe_ms_ = millis();
#ifdef USE_BINARY_SENSOR
  if (this->module_ready_binary_sensor_ != nullptr)
    this->module_ready_binary_sensor_->publish_state(false);
#endif
  this->publish_event_("Module not responding");
}

void Fp002Component::handle_note_(uint8_t nid, const uint8_t *data, size_t len) {
  switch (nid) {
    case NID_READY: {
      ESP_LOGI(TAG, "FP002 module reports ready");
      this->mark_ready_();
      break;
    }
    case NID_FACE_STATE:
      if (len >= 1) {
        ESP_LOGV(TAG, "Face/palm state update: 0x%02X", data[0]);
      }
      if (len >= 2) {
        // state is an int16_t (s_note_data_face, manual 3.2.2); all defined values
        // are < 256, so OR-ing both bytes reads it regardless of byte order.
        int16_t state = static_cast<int16_t>(data[0] | data[1]);
        if (state != FACE_STATE_NOFACE)
          this->verify_face_seen_ = true;
      }
      break;
    case NID_EYE_STATE:
      if (len >= 1) {
        ESP_LOGV(TAG, "Eye state update: 0x%02X", data[0]);
      }
      break;
    case NID_OTA_DONE:
      ESP_LOGI(TAG, "OTA update finished (result=0x%02X)", len >= 1 ? data[0] : 0xFF);
      break;
    case NID_UNKNOWNERROR:
      ESP_LOGW(TAG, "Module reported an unknown error via NOTE");
      break;
    default:
      ESP_LOGV(TAG, "Unhandled NOTE nid=0x%02X len=%u", nid, (unsigned) len);
      break;
  }
}

void Fp002Component::handle_reply_(uint8_t mid, uint8_t result, const uint8_t *data, size_t len) {
  // MID_VERIFY -------------------------------------------------------------
  if (mid == MID_VERIFY) {
    if (this->pending_cmd_ != Fp002PendingCmd::VERIFY) {
      // Late reply of a verify we already aborted (MID_RESET) - not ours anymore.
      ESP_LOGV(TAG, "Ignoring stale MID_VERIFY reply (result=0x%02X)", result);
      return;
    }
    this->pending_cmd_ = Fp002PendingCmd::NONE;
    this->last_command_done_ms_ = millis();

    // Return data on success: user_id(2, MSB first), user_name(32), admin(1),
    // unlockStatus(1) = 36 bytes total.
    if (result == MR_SUCCESS && len >= 36) {
      uint16_t user_id = (static_cast<uint16_t>(data[0]) << 8) | data[1];
      size_t name_len = strnlen(reinterpret_cast<const char *>(data + 2), 32);
      std::string user_name(reinterpret_cast<const char *>(data + 2), name_len);
      bool admin = data[34] != 0;
      uint8_t unlock_status = data[35];

      ESP_LOGI(TAG, "Face/palm recognized: id=%u name='%s' admin=%s unlock_status=0x%02X", user_id,
                user_name.c_str(), admin ? "yes" : "no", unlock_status);

#ifdef USE_BINARY_SENSOR
      if (this->face_recognized_binary_sensor_ != nullptr) {
        this->face_recognized_binary_sensor_->publish_state(true);
        // Pulse: back to off after a moment, so the next recognition (even of the
        // same person) is a fresh off->on change that HA automations see.
        this->set_timeout("face_recognized_off", FACE_RECOGNIZED_PULSE_MS, [this]() {
          this->face_recognized_binary_sensor_->publish_state(false);
        });
      }
#endif
#ifdef USE_BINARY_SENSOR
      // Like the name/id sensors, this describes the last recognized user.
      if (this->recognized_user_admin_binary_sensor_ != nullptr)
        this->recognized_user_admin_binary_sensor_->publish_state(admin);
#endif
#ifdef USE_TEXT_SENSOR
      if (this->recognized_user_name_text_sensor_ != nullptr)
        this->recognized_user_name_text_sensor_->publish_state(user_name);
#endif
#ifdef USE_SENSOR
      if (this->recognized_user_id_sensor_ != nullptr)
        this->recognized_user_id_sensor_->publish_state(user_id);
#endif
      if (!this->last_verify_matched_ || this->last_recognized_id_ != user_id) {
        this->publish_event_("Recognized: " + user_name + " (ID " + std::to_string(user_id) + ")");
      }
      this->last_verify_matched_ = true;
      this->last_recognized_id_ = user_id;
      if (this->recognition_led_)
        this->start_led_blinks_(FP002_LED_GREEN, 2);
      this->face_recognized_callback_.call(user_id, user_name, admin);
    } else {
      ESP_LOGD(TAG, "Verify finished without a match (result=0x%02X)", result);
#ifdef USE_BINARY_SENSOR
      if (this->face_recognized_binary_sensor_ != nullptr)
        this->face_recognized_binary_sensor_->publish_state(false);
#endif
      const bool face_seen =
          this->verify_face_seen_ || result == MR_FAILED4_LIVENESSCHECK || result == MR_FAILED4_UNKNOWN_HANDUSER;
      if (face_seen) {
        this->publish_event_(std::string("Rejected: not recognized (") + result_name_(result) + ")");
        // Only a real rejection (a face/palm was there), not an empty-scene timeout.
        if (this->recognition_led_)
          this->start_led_blinks_(FP002_LED_RED, 2);
      }
      this->last_verify_matched_ = false;
      this->face_rejected_callback_.call(result, face_seen);
    }
    return;
  }

  // MID_ENROLL_SINGLE --------------------------------------------------------
  if (mid == MID_ENROLL_SINGLE) {
    if (!this->reply_matches_(mid)) {
      ESP_LOGW(TAG, "Ignoring late MID_ENROLL_SINGLE reply (result=0x%02X)", result);
      return;
    }
    // Return data: user_id_heb(1), user_id_leb(1), face_direction/status(1).
    if (len >= 2) {
      uint16_t user_id = (static_cast<uint16_t>(data[0]) << 8) | data[1];
      if (result == MR_SUCCESS && user_id == 0xFFFF) {
        // Only expected for the interactive multi-direction flow, but handle it
        // defensively: this isn't final yet, keep waiting for the real reply.
        ESP_LOGD(TAG, "Enroll in progress...");
        this->command_started_ms_ = millis();  // extend the watchdog
        return;
      }
      this->pending_cmd_ = Fp002PendingCmd::NONE;
      this->last_command_done_ms_ = millis();

      if (result == MR_SUCCESS) {
        ESP_LOGI(TAG, "Enrolled '%s' successfully as user id %u", this->pending_enroll_name_.c_str(), user_id);
        this->set_led_steady_(LED_NONE);  // enroll ended -> LED off after this blink
        this->start_led_blinks_(FP002_LED_GREEN, 1);
        this->publish_enroll_status_("Done: " + this->pending_enroll_name_ + " (ID " + std::to_string(user_id) + ")",
                                     NUM_ENROLL_DIRECTIONS);
        this->publish_event_("Enrolled: " + this->pending_enroll_name_ + " (ID " + std::to_string(user_id) + ")");
        this->enroll_success_callback_.call(user_id, this->pending_enroll_name_, this->pending_enroll_admin_);
        this->refresh_user_list(false);
      } else {
        ESP_LOGW(TAG, "Enroll of '%s' failed (result=0x%02X)", this->pending_enroll_name_.c_str(), result);
        this->set_led_steady_(LED_NONE);  // enroll ended -> LED off
        this->publish_enroll_status_(std::string("Failed: ") + result_name_(result), 0);
        this->publish_event_("Enroll of '" + this->pending_enroll_name_ + "' failed: " + result_name_(result));
        this->enroll_failed_callback_.call(result);
      }
    } else {
      this->pending_cmd_ = Fp002PendingCmd::NONE;
      this->last_command_done_ms_ = millis();
      ESP_LOGW(TAG, "Enroll reply too short (result=0x%02X)", result);
      this->set_led_steady_(LED_NONE);  // enroll ended -> LED off
      this->publish_enroll_status_(std::string("Failed: ") + result_name_(result), 0);
      this->publish_event_("Enroll of '" + this->pending_enroll_name_ + "' failed: " + result_name_(result));
      this->enroll_failed_callback_.call(result);
    }
    return;
  }

  // MID_ENROLL - one direction of the interactive 5-direction enroll ---------
  if (mid == MID_ENROLL) {
    if (!this->reply_matches_(mid)) {
      ESP_LOGW(TAG, "Ignoring late MID_ENROLL reply (result=0x%02X)", result);
      return;
    }
    this->pending_cmd_ = Fp002PendingCmd::NONE;
    this->last_command_done_ms_ = millis();

    if (result != MR_SUCCESS || len < 3) {
      ESP_LOGW(TAG, "Interactive enroll of '%s' failed on direction %u/5 (result=0x%02X)",
                this->pending_enroll_name_.c_str(), this->enroll_direction_index_ + 1, result);
      this->interactive_enroll_active_ = false;
      this->set_led_steady_(LED_NONE);  // enroll ended -> LED off
      this->publish_enroll_status_(std::string("Failed: ") + result_name_(result), 0);
      this->publish_event_("Enroll of '" + this->pending_enroll_name_ + "' failed: " + result_name_(result));
      this->enroll_failed_callback_.call(result);
      return;
    }

    uint16_t user_id = (static_cast<uint16_t>(data[0]) << 8) | data[1];
    uint8_t face_bitmap = data[2];

    if (user_id != 0xFFFF) {
      // All 5 directions captured - the module just created the user.
      ESP_LOGI(TAG, "Enrolled '%s' successfully as user id %u (interactive, bitmap=0x%02X)",
                this->pending_enroll_name_.c_str(), user_id, face_bitmap);
      this->interactive_enroll_active_ = false;
      this->set_led_steady_(LED_NONE);  // enroll ended -> LED off after this blink
      this->start_led_blinks_(FP002_LED_GREEN, 1);
      this->publish_enroll_status_("Done: " + this->pending_enroll_name_ + " (ID " + std::to_string(user_id) + ")",
                                   NUM_ENROLL_DIRECTIONS);
      this->publish_event_("Enrolled: " + this->pending_enroll_name_ + " (ID " + std::to_string(user_id) + ")");
      this->enroll_success_callback_.call(user_id, this->pending_enroll_name_, this->pending_enroll_admin_);
      this->refresh_user_list(false);
      return;
    }

    // One more direction captured, more still to go - blink once, then the
    // loop() step-sequencer sends the next direction once the blink is done.
    ESP_LOGD(TAG, "Interactive enroll: direction %u/5 captured (bitmap=0x%02X)", this->enroll_direction_index_ + 1,
              face_bitmap);
    this->enroll_direction_index_++;
#ifdef USE_SENSOR
    if (this->enroll_progress_sensor_ != nullptr)
      this->enroll_progress_sensor_->publish_state(this->enroll_direction_index_);
#endif
    this->start_led_blinks_(FP002_LED_GREEN, 1);
    return;
  }

  // MID_DELUSER (either face 0x20 or palm-vein 0x80) ------------------------
  if (mid == MID_DELUSER_FACE || mid == MID_DELUSER_PALM) {
    if (!this->reply_matches_(mid)) {
      ESP_LOGW(TAG, "Ignoring late delete reply for user ID %u (result=0x%02X)", this->pending_delete_user_id_, result);
      return;
    }
    this->pending_cmd_ = Fp002PendingCmd::NONE;
    this->last_command_done_ms_ = millis();

    if (result == MR_SUCCESS) {
      ESP_LOGI(TAG, "Deleted user id %u", this->pending_delete_user_id_);
      this->publish_event_("Deleted user ID " + std::to_string(this->pending_delete_user_id_));
      this->delete_success_callback_.call(this->pending_delete_user_id_);
      this->refresh_user_list(false);
    } else {
      ESP_LOGW(TAG, "Delete of user id %u failed (result=0x%02X)", this->pending_delete_user_id_, result);
      this->publish_event_("Delete of user ID " + std::to_string(this->pending_delete_user_id_) +
                           " failed: " + result_name_(result));
      this->delete_failed_callback_.call(this->pending_delete_user_id_, result);
    }
    return;
  }

  // MID_DELALL ---------------------------------------------------------------
  if (mid == MID_DELALL) {
    if (!this->reply_matches_(mid)) {
      ESP_LOGW(TAG, "Ignoring late bulk delete reply (result=0x%02X)", result);
      return;
    }
    this->pending_cmd_ = Fp002PendingCmd::NONE;
    this->last_command_done_ms_ = millis();

    if (result == MR_SUCCESS) {
      ESP_LOGI(TAG, "Bulk delete completed");
      this->publish_event_(std::string("Deleted ") + delete_type_name_(this->pending_delete_all_type_));
      this->delete_all_success_callback_.call();
      this->refresh_user_list(false);
    } else {
      ESP_LOGW(TAG, "Bulk delete failed (result=0x%02X)", result);
      this->publish_event_(std::string("Bulk delete failed: ") + result_name_(result));
      this->delete_failed_callback_.call(0, result);
    }
    return;
  }

  // MID_GET_ALL_USERID ---------------------------------------------------------
  if (mid == MID_GET_ALL_USERID) {
    if (!this->reply_matches_(mid)) {
      ESP_LOGW(TAG, "Ignoring late user list reply (result=0x%02X)", result);
      return;
    }
    const bool palm = this->pending_cmd_ == Fp002PendingCmd::REFRESH_PALM_LIST;
    this->pending_cmd_ = Fp002PendingCmd::NONE;
    this->last_command_done_ms_ = millis();
    // Palm-vein ids are 501-800; the palm bitmap (fmt=2) is sized for 300 users,
    // so bit n is taken as id 501 + n (the face bitmap's bit n is id 1 + n).
    const uint32_t first_id = palm ? 501 : 1;

    if (result == MR_SUCCESS && len >= 2) {
      uint16_t reported_count = (static_cast<uint16_t>(data[0]) << 8) | data[1];
      std::string ids_csv;
      uint32_t found = 0;
      for (size_t byte_idx = 2; byte_idx < len; byte_idx++) {
        uint8_t b = data[byte_idx];
        for (uint8_t bit = 0; bit < 8; bit++) {
          if (b & (1 << bit)) {
            uint32_t user_id = (byte_idx - 2) * 8 + bit + first_id;
            if (!ids_csv.empty())
              ids_csv += ",";
            ids_csv += std::to_string(user_id);
            found++;
          }
        }
      }
      ESP_LOGI(TAG, "Registered %s users: %" PRIu32 " (module reported %u): %s", palm ? "palm-vein" : "face", found,
                reported_count, ids_csv.empty() ? "(none)" : ids_csv.c_str());
#ifdef USE_TEXT_SENSOR
      text_sensor::TextSensor *ids_ts =
          palm ? this->registered_palm_user_ids_text_sensor_ : this->registered_user_ids_text_sensor_;
      if (ids_ts != nullptr)
        ids_ts->publish_state(ids_csv);
#endif
#ifdef USE_SENSOR
      sensor::Sensor *count_s = palm ? this->registered_palm_user_count_sensor_ : this->registered_user_count_sensor_;
      if (count_s != nullptr)
        count_s->publish_state(found);
#endif
      this->user_list_updated_callback_.call();
    } else {
      ESP_LOGW(TAG, "Failed to get registered %s user list (result=0x%02X)", palm ? "palm-vein" : "face", result);
    }
    // Every face-list refresh (boot, enroll, delete) is followed by the palm list.
    if (!palm && this->palm_list_wanted_())
      this->refresh_user_list(true);
    return;
  }

  // MID_RESET / MID_GETSTATUS / MID_GET_VERSION / MID_LED_CONTROL ------------
  if (mid == MID_RESET) {
    if (!this->reply_matches_(mid)) {
      ESP_LOGV(TAG, "Ignoring late MID_RESET reply (result=0x%02X)", result);
      return;
    }
    this->pending_cmd_ = Fp002PendingCmd::NONE;
    this->last_command_done_ms_ = millis();
    ESP_LOGD(TAG, "Module acknowledged reset (result=0x%02X)", result);
    return;
  }
  if (mid == MID_GETSTATUS) {
    if (this->pending_cmd_ == Fp002PendingCmd::GET_STATUS) {
      this->pending_cmd_ = Fp002PendingCmd::NONE;
      this->last_command_done_ms_ = millis();
    }
    uint8_t status = len >= 1 ? data[0] : 0xFF;
    ESP_LOGD(TAG, "Module status: 0x%02X (result=0x%02X)", status, result);
    if (!this->ready_ && result == MR_SUCCESS) {
      ESP_LOGI(TAG, "FP002 module answered status probe - treating it as ready");
      if (status != MS_STANDBY)
        this->send_command_(MID_RESET, {}, Fp002PendingCmd::RESET, 2000);  // stop leftover work
      this->mark_ready_();
    }
    return;
  }
  if (mid == MID_GET_VERSION) {
    size_t vlen = strnlen(reinterpret_cast<const char *>(data), len);
    std::string version(reinterpret_cast<const char *>(data), vlen);
    ESP_LOGI(TAG, "Module version: %s", version.c_str());
    return;
  }
  if (mid == MID_LED_CONTROL) {
    ESP_LOGV(TAG, "Module acknowledged LED control (result=0x%02X)", result);
    if (this->led_acks_pending_ > 0)
      this->led_acks_pending_--;
    return;
  }

  ESP_LOGV(TAG, "Unhandled REPLY for mid=0x%02X result=0x%02X len=%u", mid, result, (unsigned) len);
}

}  // namespace fp002
}  // namespace esphome
