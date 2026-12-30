/**
 ******************************************************************************
 * @file           : app_Motion.c
 * @author         : [Your Name/Team]
 * @version        : V1.2
 * @date           : 2026-03-11
 * @brief          : 核心运动控制任务，负责整车状态机、姿态解算及底盘/刀盘驱动
 *
 * @note           任务优先级: 高 (High / Real-Time)
 *
 * 主要功能：
 * 1. 严格控制 10ms (100Hz) 的绝对执行周期 (vTaskDelayUntil)
 * 2. 执行最高优先级的硬件安全检测 (碰撞杆、急停开关)
 * 3. 运行 IMU 姿态解算 (100Hz)，判断设备是否处于坡道倾斜状态
 * 4. 降频 (50Hz) 执行运动控制逻辑：读取摇杆输入、处理超声波避障限速
 * 5. 处理软件状态机：通信防失联保护、组合解锁逻辑
 * 6. 控制巡航模式、推杆高度 (Lifter)、割草刀盘转速与底盘速度平滑 (Ramp)
 *
 * 注意事项：
 * - 本任务是系统的“心脏”，耗时操作必须严格控制，切勿在此处使用阻塞型延时。
 ******************************************************************************
 */
#include "app_context.h"
#include "FreeRTOS.h"
#include "task.h"
#include "main.h"
#include "cmsis_os.h"
#include "bsp_imu_solver.h"
#include "serial_port.h"
#include "cruise_control.h"
#include "tricolor_led.h"
#include "lifter.h"
#include "tim.h"
#include "BladeMotor.h"
#include "sr04_uart.h"
#include "connet_check.h"
#include "AXEBMS_RS485.h"
#include "icm42688.h"
#include "remote_backend.h"
#include "pairing_receiver.h"
#include "safety_ownership_gate.h"
#include "flipsky_can.h"
#include "telemetry_snapshot.h"
#include "../../../experiments/ticket03/battery_status.h"
#include "../../../experiments/ticket03/ultrasonic_control.h"
#include "odrive_can.h"
#include "sens_ibus_usart2.h"
#include "blade_manual_control.h"
#include "blade_hil_uart_debug.h"
#if EXP3_PWM_PROBE_ENABLED
#include "../../../experiments/ticket03/exp3_board.h"
#include "../../../experiments/ticket03/exp3_blade_adapter.h"
#endif
#if REMOTE_BACKEND_FLYSKY_IBUS
static BladeManualControl_t g_blade_manual_control;
#if EXP3_PWM_PROBE_ENABLED
static Exp3PwmDiag g_exp3_pwm_diag;
#endif
#endif
#include <string.h>
#include <stdlib.h>


#include "chassis_control.h"
#include "tricolor_led.h"
// #include "chassis_control.h"
extern AppContext_t g_app;
extern AXEBMS_RS485 my_bms;

extern uint8_t api_lockout;
extern uint32_t last_host_cmd_tick;
#if MOWER_CH8_CONTROL_ENABLED
static ControlSource_t g_control_source;
static HostControlSnapshot_t g_host_snapshot;
static void ApplyControlSourceActuators(void);
#endif
/* ============================================================ */
/*   功能开关配置                                                */
/* ============================================================ */
/* PD1 vehicle emergency button: active high, enabled by default.
 * Set to 0 only for an explicitly requested bench bypass.
 */
#ifndef VEHICLE_ESTOP_ENABLED
#define VEHICLE_ESTOP_ENABLED 1
#endif
#if (VEHICLE_ESTOP_ENABLED != 0) && (VEHICLE_ESTOP_ENABLED != 1)
#error "VEHICLE_ESTOP_ENABLED must be 0 or 1"
#endif
#if MOWER_BLADE_OK_ENABLED && !VEHICLE_ESTOP_ENABLED && !MOWER_NAV_TEST_ESTOP_BYPASS
#error "Production firmware requires PD1 emergency stop. Set VEHICLE_ESTOP_ENABLED=1."
#endif

static bool VehicleEmergencyActive(void)
{
#if VEHICLE_ESTOP_ENABLED
  return HAL_GPIO_ReadPin(GPIOD, GPIO_PIN_1) == GPIO_PIN_SET;
#else
  return false;
#endif
}

void Check_Unlock_Sequence();
void App_Init(void);
void Modules_Init(void);
void System_Start_Comm(void);
#if MOWER_BLADE_OK_ENABLED
static Exp3PwmEvent g_motion_blade_event;
static bool g_motion_blade_event_ready;
#endif
static void RefreshSafetyOwnershipGate(void);
static void EnforceSafetyOwnershipStop(void);
static void RefreshTelemetrySnapshot(const RemoteCommand_t *command,
                                     const RemoteSafetyInput_t *safety,
                                     bool command_available,
                                     uint32_t now_ms);
#if BLADE_HIL_UART_DEBUG_ENABLED
static void TraceBladeHil(const RemoteCommand_t *command,
                          const BladeManualControlInput_t *input,
                          BladeManualState_t previous_state,
                          uint32_t previous_event_sequence,
                          uint32_t compare);
#endif
static void RefreshUltrasonicDistances(uint16_t throttle, uint16_t steering)
{
  if (g_app.cfg_ultrasonic_en == 1U)
  {
#if MOWER_BLADE_OK_ENABLED && REMOTE_BACKEND_FLYSKY_IBUS
    float distances[SR04_SENSOR_COUNT];
    if (SR04_ReadLastDistances(distances))
    {
      g_app.d1 = distances[0];
      g_app.d2 = distances[1];
      g_app.d3 = distances[2];
      g_app.d4 = distances[3];
      return;
    }

    /* A disconnected module must not leave an old stop latched. Keep a
     * close-range restriction until the operator releases both sticks;
     * clearing while a stick is held could unexpectedly start motion. */
    const bool was_near = g_app.d1 <= MOWER_ULTRASONIC_ESCAPE_CM ||
                          g_app.d2 <= MOWER_ULTRASONIC_ESCAPE_CM ||
                          g_app.d3 <= MOWER_ULTRASONIC_ESCAPE_CM ||
                          g_app.d4 <= MOWER_ULTRASONIC_ESCAPE_CM;
    if (was_near && (abs((int)throttle - 2048) > 2048.0f * RC_DEADZONE ||
                     abs((int)steering - 2048) > 2048.0f * RC_DEADZONE)) return;
#else
    (void)throttle;
    (void)steering;
    g_app.d1 = SR04_GetDistance(0);
    g_app.d2 = SR04_GetDistance(1);
    g_app.d3 = SR04_GetDistance(2);
    g_app.d4 = SR04_GetDistance(3);
    return;
#endif
  }
  g_app.d1 = g_app.d2 = g_app.d3 = g_app.d4 = SR04_NO_DISTANCE_CM;
}

/* USER CODE BEGIN Header_StartTask_Motion */
/**
 * @brief Function implementing the Task_Motion thread.
 * @param argument: Not used
 * @retval None
 */
/* USER CODE END Header_StartTask_Motion */
void StartTask_Motion(void *argument)
{
  /* USER CODE BEGIN StartTask_Motion */

  // 1. 启动通信接口 (开启中断接收)
  // 此时队列已就绪，中断产生的数据可以安全入队
  System_Start_Comm();

  // 2. 初始化各功能模块
  // 此时可以使用 osDelay，串口打印也能正常发出
  Modules_Init();

  // 3. 初始化应用层参数
  App_Init();

  // 4. 打印初始化完成
  Serial_Printf(SERIAL_PORT_2, "[INIT] System Ready. Entering Control Loop.\r\n");

  // 1. 初始化时序变量
  TickType_t xLastWakeTime = xTaskGetTickCount();
  const TickType_t xFrequency = pdMS_TO_TICKS(10); // 10ms 周期

  // IMU 时间戳
  g_app.last_imu_tick = g_app.imu.last_valid_ms;

  // 分频计数器
  uint8_t control_divider = 0;
#if MOTOR_DRIVER_USED == DRIVER_TYPE_OID
  uint8_t oid_hb_cycle = 0;
#endif

  // 旋钮状态记录
#if !MOWER_CH8_CONTROL_ENABLED
  static uint8_t last_height_knob = 0xFF;
#endif
  /* Infinite loop */
  for (;;)
  {
    // Serial_Printf(SERIAL_PORT_2, "Ctrl_Mode=%u\r\n", Ctrl_Mode);
    // Control_Update();
    // Serial_Printf(SERIAL_PORT_2, "knob_gear=%d\r\n", g_app.knob_gear);
    // Serial_Printf(SERIAL_PORT_2, "user_set_speed: %f\r\n", g_app.user_set_speed);
    // === 1. 绝对延时 (确保严格 10ms 周期) ===
    vTaskDelayUntil(&xLastWakeTime, xFrequency);
    uint32_t motion_start_ms = HAL_GetTick();

    // === 2. 安全检测 (最高优先级) ===
    /* Record each physical cause even if another cause has already latched. */
    const bool collision_now = g_app.cfg_collision_en == 1U &&
        HAL_GPIO_ReadPin(GPIOD, GPIO_PIN_0) == GPIO_PIN_RESET;
    const bool emergency_now = VehicleEmergencyActive();
    if (collision_now) g_app.collision_reason_latched = 1U;
    if (emergency_now) g_app.emergency_reason_latched = 1U;
    if (g_app.physical_safety_latched == 0U)
    {
      // A. 碰撞杆检测 (PD0)
      if (g_app.cfg_collision_en == 1)
      {
        if (collision_now)
        {
          g_app.physical_safety_latched = 1U;
          g_app.g_collision_latched = 1;
          g_app.g_system_report_state = REPORT_FAULT_COLLISION;

          chassis_stop();
          BladeMotor_SetSpeed(BLADE_SPEED_OFF);
        }
      }

      // B. 急停按钮检测 (PD1)
      if (emergency_now)
      {
        g_app.physical_safety_latched = 1U;
        g_app.g_collision_latched = 1;
        g_app.g_system_report_state = REPORT_FAULT_EMERGENCY_BTN;

        chassis_stop();
        BladeMotor_SetSpeed(BLADE_SPEED_OFF);
      }

      // ============================================================
      // <<<---  C.  倾翻/侧翻保护检测 (100Hz 实时检测) --->>>
      // ============================================================
//       if (g_app.cfg_tilt_sensor_en == 1)
//       {
//         // 当 Pitch(前后坡度) 或 Roll(侧倾角度) 的绝对值超过 60 度时触发
//         if (fabsf(imu_data.pitch) > 15.0f || fabsf(imu_data.roll) > 40.0f)
//         {
//           g_app.physical_safety_latched = 1U;
//           g_app.g_collision_latched = 1;                   // 触发安全锁存，锁定底盘
//           g_app.g_system_report_state = REPORT_FAULT_TILT; // 报告侧翻故障 (状态码 3)

// #if USE_CHASSIS_CONTROL
//           chassis_stop(); // 紧急切断底盘动力
// #else
//           MotionControl_Parking(g_app.is_on_slope);
// #endif
//           BladeMotor_SetSpeed(BLADE_SPEED_OFF); // 紧急切断割刀动力 (瞬时关刀)

//           Serial_Printf(SERIAL_PORT_2, "[SAFETY] Rollover Detected! Pitch:%.1f, Roll:%.1f. System Latched!\r\n",
//                         imu_data.pitch, imu_data.roll);
//         }
//       }
    }
#if REMOTE_BACKEND_A28_E34
    if (HAL_GPIO_ReadPin(GPIOD, GPIO_PIN_3) == 0)
    {
      // 重新开始配对模式
      pairing_receiver_init();
      osDelay(100);
      uint32_t start_tick = HAL_GetTick();
      Serial_Printf(SERIAL_PORT_2, "Start Pairing Receiver...\r\n");

      // 3. 进入等待循环 (条件：未成功 且 未超时10秒)
      while (pairing_receiver_get_state() != PAIRING_SUCCESS)
      {
        g_app.g_system_report_state = REPORT_FAULT_COMM_ING;
        pairing_receiver_task();
        osDelay(10);
        Serial_Printf(SERIAL_PORT_2, "State: %d\r\n", pairing_receiver_get_state());
        // 必须有延时，让 StartTask_Comm 接收数据
        osDelay(10);

        // 超时判断 (10秒 = 10000ms)
        if (HAL_GetTick() - start_tick > 10000)
        {
          pairing_receiver_init();
          osDelay(100);
          start_tick = HAL_GetTick();
        }
      }

      if (pairing_receiver_get_state() == PAIRING_SUCCESS)
      {
        g_app.g_system_report_state = REPORT_FAULT_COMM_SUCCESS;
        Serial_Printf(SERIAL_PORT_2, "[Auto-Pair] Success!\r\n");
      }
    }
#endif

    // === 3. IMU 姿态解算 (100Hz) ===
    if (AppImu_Update(&g_app.imu, &g_app.accval, &g_app.gyroval))
    {
      g_app.last_imu_tick = g_app.imu.last_valid_ms;
      g_app.is_on_slope = (fabsf(imu_data.roll) > 4.0f || fabsf(imu_data.pitch) > 4.0f);
    }
    /* IMU errors are diagnostic only. Always advance the safety/timeout path. */
    RefreshSafetyOwnershipGate();
    EnforceSafetyOwnershipStop();
#if MOWER_CH8_CONTROL_ENABLED
    ApplyControlSourceActuators();
#endif
#if MOWER_GRASS_BAG_CH6_ENABLED && !MOWER_CH8_CONTROL_ENABLED
    {
      RemoteCommand_t bag_command = {0};
      GrassBagTarget_t bag_target = GRASS_BAG_TARGET_UNKNOWN;
      static uint8_t bag_previous_mode = 0xFFU;
      bool bag_connected = HAL_GPIO_ReadPin(GPIOD, GPIO_PIN_10) == GPIO_PIN_RESET;
      bool bag_safety_ok = !g_app.physical_safety_latched && !g_app.g_collision_latched &&
          !VehicleEmergencyActive() &&
          !(g_app.cfg_collision_en && HAL_GPIO_ReadPin(GPIOD, GPIO_PIN_0) == GPIO_PIN_RESET) &&
          !(g_app.cfg_tilt_sensor_en &&
            (fabsf(imu_data.pitch) > 15.0f || fabsf(imu_data.roll) > 40.0f));
      bool bag_manual_allowed = RemoteBackend_GetCommand(&bag_command) && Ctrl_Mode == 0U &&
          bag_command.run_permitted && bag_connected && bag_safety_ok &&
          SafetyOwnershipGate_IsOwnerPermitted(EXECUTION_OWNER_MANUAL_REMOTE);
      bool bag_api_allowed = Ctrl_Mode == 2U && bag_connected && bag_safety_ok &&
          (uint32_t)(HAL_GetTick() - last_host_cmd_tick) < API_TIMEOUT_MS;
      /* Stop the outgoing owner's action before enabling the incoming owner. */
      bool mode_changed = bag_previous_mode != Ctrl_Mode;
      bag_previous_mode = Ctrl_Mode;
      Lifter_SetGrassBagPermission(!mode_changed && (bag_manual_allowed || bag_api_allowed));
      if (RemoteBackend_AdvanceGrassBag(!mode_changed && bag_manual_allowed, &bag_target))
        Lifter_SetGrassBagTarget(bag_target == GRASS_BAG_TARGET_OPEN ? 1U : 0U);
    }
#endif

    // === 4. 运动控制逻辑 (50Hz - 每 50ms 执行一次) ===
    control_divider++;
#if MOTOR_DRIVER_USED == DRIVER_TYPE_OID
    chassis_control_poll_oid_actual_speed(control_divider);
    /* Stagger OID heartbeats (100 ms per node) across slots 1..4 on opposite
     * nodes from that slot's speed query, avoiding same-ID TX/RX collisions
     * and keeping slot 5 dedicated to wheel velocity commands. */
    if (oid_hb_cycle == 0U)
    {
      switch (control_divider)
      {
      case 1: OID_Heartbeat(OID_NODE_RL); break;
      case 2: OID_Heartbeat(OID_NODE_RR); break;
      case 3: OID_Heartbeat(OID_NODE_FL); break;
      case 4: OID_Heartbeat(OID_NODE_FR); break;
      default: break;
      }
    }
#endif
    if (control_divider >= 5)
    {
      control_divider = 0;
#if MOTOR_DRIVER_USED == DRIVER_TYPE_OID
      oid_hb_cycle ^= 1U;
#endif

      // ============================================================
      //      <<<--- A. 读取输入与操作模式通道映射 --->>>
      // ============================================================
      // 1. 获取四个物理通道的原始 ADC 数据
      uint16_t raw_lx = g_app.Joystick[0]; // 左摇杆 X 轴
      uint16_t raw_ly = g_app.Joystick[1]; // 左摇杆 Y 轴
      uint16_t raw_rx = g_app.Joystick[2]; // 右摇杆 X 轴
      uint16_t raw_ry = g_app.Joystick[3]; // 右摇杆 Y 轴

      // 2. 定义映射后的抽象控制量 (默认中位 2048)
      uint16_t mapped_throttle = 2048; // 负责前进/后退
      uint16_t mapped_steering = 2048; // 负责左转/右转

      // 3. 根据遥控器下发的操作模式进行通道路由
      switch (g_app.cfg_op_mode)
      {
      case 0: // 双手1 (默认): 左手控前后(LY)，右手控左右(RX)
        mapped_throttle = raw_ly;
        mapped_steering = raw_rx;
        break;
      case 1: // 双手2: 左手控左右(LX)，右手控前后(RY)
        mapped_throttle = raw_ry;
        mapped_steering = raw_lx;
        break;
      case 2: // 单手1: 左手全包，控前后(LY)和左右(LX)
        mapped_throttle = raw_ly;
        mapped_steering = raw_lx;
        break;
      case 3: // 单手2: 右手全包，控前后(RY)和左右(RX)
        mapped_throttle = raw_ry;
        mapped_steering = raw_rx;
        break;
      default:
        mapped_throttle = raw_ly;
        mapped_steering = raw_rx;
        break;
      }

      RefreshUltrasonicDistances(mapped_throttle, mapped_steering);

      // ============================================================
      //      <<<--- 【智能版】 草袋满载检测与清理状态机 --->>>
      // ============================================================
      static uint8_t bag_fsm_state = 0;
      static uint32_t grass_present_tick = 0;
      static uint32_t grass_absent_tick = 0;

      // 🚨 新增：用于记录物理推杆开始关门动作的绝对时间戳
      static uint32_t bag_close_start_tick = 0;

// 💡 架构师提示：请根据你物理推杆的实际关门耗时（秒）调整此参数。
// 如果推杆 8 秒关完，设为 10000 即可；如果 12 秒关完，设为 14000。给机械留出 2 秒余量。
#define BAG_CLOSE_BLANKING_MS 14000 // 12秒关门机械屏蔽期

      bool is_grass_detected = (HAL_GPIO_ReadPin(GPIOD, GPIO_PIN_11) == GPIO_PIN_SET);
      bool is_grass_connected = (HAL_GPIO_ReadPin(GPIOD, GPIO_PIN_10) == GPIO_PIN_RESET);

      // 无论发生什么报警，绝对真实地记录物理连接状态
      g_app.is_bag_connected = is_grass_connected ? 1 : 0;

      // 2. 独立的防抖定时器 (双向防抖)
      if (is_grass_detected)
      {
        grass_absent_tick = 0; // 没草计时器清零
        if (grass_present_tick == 0)
          grass_present_tick = HAL_GetTick();
      }
      else
      {
        grass_present_tick = 0; // 有草计时器清零
        if (grass_absent_tick == 0)
          grass_absent_tick = HAL_GetTick();
      }

      // 计算是否达到 10 秒
      bool is_10s_grass = (grass_present_tick != 0 && (HAL_GetTick() - grass_present_tick >= 10000));
      bool is_10s_clear = (grass_absent_tick != 0 && (HAL_GetTick() - grass_absent_tick >= 10000));

      // 3. 清理流程状态机与连接检测
      if (is_grass_connected)
      {
        switch (bag_fsm_state)
        {
        case 0: // 【正常监控】
          if (is_10s_grass)
          {
            bag_fsm_state = 1; // 满载，触发报警
          }
          break;

        case 1: // 【满载报警中】
          if (g_app.g_collision_latched == 0 &&
              g_app.g_system_report_state < REPORT_DUMPING_START)
          {
            // g_app.g_system_report_state = REPORT_FAULT_BAG_FULL;
          }

          if (g_app.grass_bag_status == true)
          {
            bag_fsm_state = 2; // 用户确认开盖倒草
            grass_present_tick = 0;
            grass_absent_tick = 0;

            if (g_app.g_system_report_state == REPORT_FAULT_BAG_FULL)
            {
              g_app.g_system_report_state = REPORT_NONE;
            }
          }
          break;

        case 2: // 【倒草开盖中】
          if (g_app.grass_bag_status == false)
          {
            bag_fsm_state = 3; // 收到关盖指令，进入验证期
            grass_present_tick = 0;
            grass_absent_tick = 0;

            // 🚨【关键修复】关门瞬间，记录下当前绝对时间，开始启动机械屏蔽保护
            bag_close_start_tick = HAL_GetTick();
          }
          break;

        case 3: // 【关闭后验证阶段】
          if (is_10s_clear)
          {
            bag_fsm_state = 0; // 连续 10 秒无草，安全返回正常监控
          }
          else if (is_10s_grass)
          {
            // 🚨【核心安全屏蔽阻断】
            // 只有当推杆关门动作彻底结束（超过 12 秒屏蔽期）之后，
            // 传感器依然检测到草，才被允许重新判定为满载。
            // 这样完美避免了推杆缓慢运动、门板遮挡、机械震动瞬态电平引发的假满载误判！
            if (HAL_GetTick() - bag_close_start_tick >= BAG_CLOSE_BLANKING_MS)
            {
              bag_fsm_state = 1;
            }
          }
          break;
        }

        g_app.is_bag_full = (bag_fsm_state == 1) ? 1 : 0;
        g_app.is_bag_full_valid = 1U;
      }
      else
      {
        bag_fsm_state = 0;
        grass_present_tick = 0;
        g_app.is_bag_full = 0;
        g_app.is_bag_full_valid = 0U;
      }
      // --- C. 状态判断与执行 ---

      // 独立计算两路心跳
      bool rc_online = CheckCommunicationStatus();
      bool api_online = (HAL_GetTick() - last_host_cmd_tick < API_TIMEOUT_MS);

      // 优先级 1.遥控器和上位机都没在线！
      if (!rc_online && !api_online)
      {
        g_app.is_on_slope = 1;
        g_app.g_system_report_state = REPORT_FAULT_COMM_LOST;
        BladeMotor_SetSpeed(BLADE_SPEED_OFF);
        Cruise_Stop();
        g_app.g_collision_latched = 1;
        if (g_app.lock != 1)
        {
          Serial_Printf(SERIAL_PORT_2, "[LOCK] reason=comm_lost -> lock=1\r\n");
        }
        g_app.lock = 1; // 通信丢失自动上锁

        // ============================================================
        // 强制同步 UI 状态，防止遥控器图标卡死
        // ============================================================
        g_app.receiver_status[STATUS_INDEX_LOCK] = 0;        // 告诉遥控器已上锁
        g_app.receiver_status[STATUS_INDEX_BLADE_SPEED] = 0; // 告诉遥控器刀盘已停
      }
      // 优先级 2: 物理故障 (锁存状态)
      else if (g_app.g_collision_latched)
      {
        g_app.is_on_slope = 1;
        BladeMotor_SetSpeed(BLADE_SPEED_OFF);
        Cruise_Stop();

        if (g_app.lock != 1)
        {
          Serial_Printf(SERIAL_PORT_2, "[LOCK] reason=fault_latched -> lock=1\r\n");
        }
        g_app.lock = 1; // 故障自动上锁

#if REMOTE_BACKEND_A28_E34
        if (Ctrl_Mode == 0)
        {
          Check_Unlock_Sequence();
        }
#endif
        // 强制同步 UI 状态，防止遥控器图标卡死
        // ============================================================
        g_app.receiver_status[STATUS_INDEX_LOCK] = 0;        // 告诉遥控器已上锁
        g_app.receiver_status[STATUS_INDEX_BLADE_SPEED] = 0; // 告诉遥控器刀盘已停
      }
      // 优先级 3: 正常运行 (至少有一方在线，且未撞车)
      else
      {
        if (g_app.g_system_report_state == REPORT_FAULT_COMM_LOST)
          g_app.g_system_report_state = REPORT_NONE;

        // 【预留给遥控器屏幕】以后你修改遥控器LVGL代码时，可以发一个命令清零
        // 比如：如果遥控器发来一个标志位 g_app.cfg_api_enable == 1
        // if (g_app.cfg_api_enable == 1) { api_lockout = 0; }

        // ============================================================
        //      <<<--- 软件锁 (Lock) 逻辑 ---<<<(仅限遥控模式，API由上位机接管)
        // ============================================================
        // 双键解锁/上锁
#if REMOTE_BACKEND_A28_E34
        if (Ctrl_Mode == 0)
        {

          // 2. 判断按键状态 (两个解锁键是否都按下了)
          bool is_auto_mode = (Cruise_GetState() != CRUISE_OFF);
          bool keys_pressed = g_app.key[KEY_INDEX_UNLOCK_A] && g_app.key[KEY_INDEX_UNLOCK_B];
          bool keys_released = !g_app.key[KEY_INDEX_UNLOCK_A] && !g_app.key[KEY_INDEX_UNLOCK_B];
          uint8_t unlock_confirm = (g_app.key[KEY_INDEX_BLADE_SPEED_3] == 1) ? 1 : 0;
          uint8_t unlock_hit = (keys_pressed && g_app.lock == 1 && unlock_confirm) ? 1 : 0;
          static uint8_t last_unlock_trace = 0xFF;
          uint8_t unlock_trace = (keys_pressed ? 0x01 : 0x00) |
                                 (unlock_confirm ? 0x02 : 0x00) |
                                 (unlock_hit ? 0x04 : 0x00);
          if (unlock_trace != last_unlock_trace)
          {
            last_unlock_trace = unlock_trace;
            // Serial_Printf(SERIAL_PORT_2,
            //               "[UNLOCK] keys=%u confirm=%u hit=%u k0=%u k1=%u k7=%u lock=%u\r\n",
            //               keys_pressed ? 1 : 0, unlock_confirm, unlock_hit,
            //               g_app.key[KEY_INDEX_UNLOCK_A], g_app.key[KEY_INDEX_UNLOCK_B],
            //               g_app.key[KEY_INDEX_BLADE_SPEED_3], g_app.lock);
          }

          if (keys_pressed)
          {

            if (g_app.lock == 1)
            {
              // 开锁提示弹窗 0关闭 1开启
              g_app.Unlock_tips = 1;
              // 按下确认键 (Gear 3) 执行解锁
              if (g_app.key[KEY_INDEX_BLADE_SPEED_3] == 1)
              {
                g_app.Unlock_tips = 0;
                g_app.lock = 0;                               // 解锁
                g_app.receiver_status[STATUS_INDEX_LOCK] = 1; // 反馈给遥控器
              }
            }
          }
          else if (keys_released && is_auto_mode == false)
          {
            g_app.Unlock_tips = 0;
            if (g_app.lock == 0)
            {

              g_app.lock = 1; // 上锁
              g_app.receiver_status[STATUS_INDEX_LOCK] = 0;
              g_app.receiver_status[STATUS_INDEX_BLADE_SPEED] = 0;
              BladeMotor_SetSpeed(BLADE_SPEED_OFF);
            }
          }
          else
            g_app.Unlock_tips = 0;
        }
#endif
        // ============================================================
        //      <<<--- 巡航控制触发逻辑 ---<<<
        // ============================================================

#if REMOTE_BACKEND_A28_E34
        // 2. 处理巡航请求触发
        if (g_app.trigger_cruise_req == 1)
        {
          // 二次安全校验：确保没撞车、没急停、没报错
          if (g_app.g_collision_latched == 0 && CheckCommunicationStatus())
          {
            Cruise_Start(); // 启动巡航

            // Serial_Printf(SERIAL_PORT_2, "[Motion] Executed Cruise Start from Context\r\n");
          }
          g_app.trigger_cruise_req = 0; // 【关键】不论是否成功开启，都清零
        }
#endif

        // ============================================================
        //      <<<--- 按键处理 (档位与刀盘) ---<<<
        // ============================================================

#if REMOTE_BACKEND_FLYSKY_IBUS
        RemoteCommand_t travel_cmd = {0};
        (void)RemoteBackend_GetCommand(&travel_cmd);
        g_app.user_set_speed = travel_cmd.travel_speed_mps;
        g_app.turn_speed = MOWER_GEAR_1_MAX_TURN_SPEED;
        g_app.receiver_status[STATUS_INDEX_GEAR] = 0U;
#else
        switch (g_app.knob_gear)
        {
        case 1:
          g_app.user_set_speed = MOWER_GEAR_1_MAX_SPEED;
          g_app.turn_speed = MOWER_GEAR_1_MAX_TURN_SPEED;
          break;
        case 2:
          g_app.user_set_speed = MOWER_GEAR_2_MAX_SPEED;
          g_app.turn_speed = MOWER_GEAR_2_MAX_TURN_SPEED;
          break;
        case 3:
          g_app.user_set_speed = MOWER_GEAR_3_MAX_SPEED;
          g_app.turn_speed = MOWER_GEAR_3_MAX_TURN_SPEED;
          break;
        default:
          g_app.user_set_speed = MOWER_GEAR_1_MAX_SPEED;
          g_app.turn_speed = MOWER_GEAR_1_MAX_TURN_SPEED;
          break; // 默认或者0档
        }
        // 更新状态回传
        g_app.receiver_status[STATUS_INDEX_GEAR] = g_app.knob_gear;
#endif

        // 2. 处理割刀 (Blade) -> 必须解锁才生效
        {
          float blade_command = BLADE_SPEED_OFF;
#if REMOTE_BACKEND_FLYSKY_IBUS
          BladeManualControlInput_t blade_input = {0};
          RemoteCommand_t rc_cmd = {0};
#if MOWER_BLADE_OK_ENABLED
          Exp3PwmEvent completed_event = {0};
          bool protocol_event = false, protocol_confirm = false, protocol_injected = false;
#endif
#if BLADE_HIL_UART_DEBUG_ENABLED
          BladeManualState_t previous_blade_state = g_blade_manual_control.state;
          uint32_t previous_consumed_event = g_blade_manual_control.last_consumed_event_sequence;
#endif
          if (Ctrl_Mode == 0)
          {
            (void)RemoteBackend_GetCommand(&rc_cmd);

            blade_input.link_fresh = rc_cmd.link_fresh;
            blade_input.timeout_latched = RemoteCommand_TimeoutStopActive(&rc_cmd);
            blade_input.frame_sequence = rc_cmd.frame_sequence;

            blade_input.physical_latched = (g_app.physical_safety_latched != 0U);
            blade_input.emergency_active = (g_app.g_system_report_state == REPORT_FAULT_EMERGENCY_BTN);
            blade_input.collision_active = (g_app.g_system_report_state == REPORT_FAULT_COLLISION);
            blade_input.tilt_active = (g_app.g_system_report_state == REPORT_FAULT_TILT);
            blade_input.software_locked = (g_app.lock != 0U);
            blade_input.remote_recoverable_latched = rc_cmd.remote_recoverable_latched;
            blade_input.remote_run_enable = rc_cmd.remote_run_enable;
            blade_input.run_permitted = rc_cmd.run_permitted;
            blade_input.selected_owner = EXECUTION_OWNER_MANUAL_REMOTE;
            blade_input.command_invalidation_sequence = rc_cmd.command_invalidation_sequence;
            blade_input.gate_stop_requested = g_app.battery.blade_inhibited ||
                !SafetyOwnershipGate_IsOwnerPermitted(EXECUTION_OWNER_MANUAL_REMOTE);

            blade_input.ch4_raw = rc_cmd.blade_start_raw;
            blade_input.ch7_raw = rc_cmd.blade_gear_raw;
            blade_input.confirmed_gear = (RemoteBladeGear_t)rc_cmd.blade_gear;
            blade_input.confirm_event_sequence = rc_cmd.confirm_event_sequence;
#if EXP3_PWM_PROBE_ENABLED
            /* OK profile: CH6 cannot authorize blade start. */
#if MOWER_BLADE_OK_ENABLED
            blade_input.confirm_event_sequence = 0U;
#endif
            blade_input.has_confirm_event = false;
#else
            if (rc_cmd.has_confirm_event && (rc_cmd.confirm_event_sequence != 0U))
            {
              blade_input.has_confirm_event = true;
              blade_input.confirm_event.version = BLADE_PROTOCOL_VERSION;
              blade_input.confirm_event.request_sequence =
                  rc_cmd.confirm_request_sequence;
              blade_input.confirm_event.event_sequence = rc_cmd.confirm_event_sequence;
            }
            else
            {
              blade_input.has_confirm_event = false;
            }
#endif

#if EXP3_PWM_PROBE_ENABLED
            {
              Exp3PwmEvent event;
#if MOWER_BLADE_OK_ENABLED
              if (g_motion_blade_event_ready)
#else
              if (exp3_board_take_pwm_event(&event))
#endif
              {
#if MOWER_BLADE_OK_ENABLED
                event = g_motion_blade_event;
                g_motion_blade_event_ready = false;
                completed_event = event;
                protocol_event = true;
                protocol_confirm = event.kind == EXP3_PWM_CONFIRM;
#endif
                Exp3BladeInput bridge = {0};
                Exp3BladeDecision decision;
                bridge.event = event;
                bridge.blade_state = BladeManualControl_GetState(&g_blade_manual_control);
                bridge.ch4_raw = blade_input.ch4_raw;
                bridge.request_sequence =
                    BladeManualControl_GetRequestSequence(&g_blade_manual_control);
                /* The mailbox event may predate a newer CH4 center/start frame. */
                bridge.ch4_epoch = exp3_board_ch4_epoch();
                bridge.baseline_event_sequence =
                    g_blade_manual_control.baseline_event_sequence;
                bridge.last_consumed_event_sequence =
                    g_blade_manual_control.last_consumed_event_sequence;
                bridge.gate_permitted =
                    SafetyOwnershipGate_IsOwnerPermitted(EXECUTION_OWNER_MANUAL_REMOTE);
                decision = exp3_blade_adapter_decide(&bridge);
                g_exp3_pwm_diag.decision_reason = decision.reason;
                g_exp3_pwm_diag.action = event.message.action;
                g_exp3_pwm_diag.request = event.message.request;
                g_exp3_pwm_diag.generation = event.message.generation;
                g_exp3_pwm_diag.ch4_epoch = bridge.ch4_epoch;
                g_exp3_pwm_diag.pending_sequence = bridge.request_sequence;
                g_exp3_pwm_diag.result_status = event.message.status;
                g_exp3_pwm_diag.last_event = (uint8_t)event.kind;
                if (decision.inject_confirm)
                {
                  BladeConfirmOK_t ok = {0};
                  ok.version = BLADE_PROTOCOL_VERSION;
                  ok.request_sequence = decision.request_sequence;
                  ok.event_sequence = decision.event_sequence;
                  BladeManualControl_InjectConfirmOK(&g_blade_manual_control, &ok);
                  g_exp3_pwm_diag.confirm_count++;
#if MOWER_BLADE_OK_ENABLED
                  protocol_injected = true;
#endif
                }
                else if (event.kind == EXP3_PWM_CONFIRM)
                {
                  g_exp3_pwm_diag.reject_count++;
                }
                if (decision.invalidate)
                {
                  blade_input.command_invalidated = true;
                }
              }
            }
#endif

            BladeManualControl_Step(&g_blade_manual_control, &blade_input);
#if MOWER_BLADE_OK_ENABLED
            if (protocol_event)
              exp3_board_complete_pwm_event(&completed_event, !protocol_confirm ||
                  (protocol_injected && BladeManualControl_GetState(&g_blade_manual_control) == BLADE_STATE_RUNNING));
#endif
            RemoteBackend_SetActiveBladeRequest(
                (BladeManualControl_GetState(&g_blade_manual_control) ==
                 BLADE_STATE_START_CONFIRM_PENDING) ?
                    BladeManualControl_GetRequestSequence(&g_blade_manual_control) : 0U);
            if ((BladeManualControl_GetState(&g_blade_manual_control) == BLADE_STATE_RUNNING) &&
                blade_input.has_confirm_event)
            {
              RemoteBackend_ConsumeConfirmEvent(rc_cmd.confirm_event_sequence);
            }
            blade_command = BladeManualControl_GetCommand(&g_blade_manual_control);

            g_app.receiver_status[STATUS_INDEX_BLADE_SPEED] =
                (BladeManualControl_GetState(&g_blade_manual_control) == BLADE_STATE_RUNNING) ? 1U : 0U;
          }

#if MOWER_BLADE_OK_ENABLED
          if (Ctrl_Mode != 0) {
            Exp3PwmEvent ignored;
            if (g_motion_blade_event_ready) {
              ignored = g_motion_blade_event;
              g_motion_blade_event_ready = false;
              exp3_board_complete_pwm_event(&ignored, false);
            }
            BladeManualControl_Reset(&g_blade_manual_control);
          }
#endif
#if MOWER_CH8_CONTROL_ENABLED
          if (Ctrl_Mode == CONTROL_MODE_API_RUN && g_control_source.api_ready)
            blade_command = BladeMotor_CommandFromGear(g_control_source.command.blade);
#endif
          BladeMotor_SetSpeedForOwner((Ctrl_Mode == 2) ? EXECUTION_OWNER_API :
                                                           EXECUTION_OWNER_MANUAL_REMOTE,
                                      blade_command);
#if EXP3_PWM_PROBE_ENABLED
          g_exp3_pwm_diag.ch4_raw = blade_input.ch4_raw;
          g_exp3_pwm_diag.blade_state =
              (uint8_t)BladeManualControl_GetState(&g_blade_manual_control);
          g_exp3_pwm_diag.gate_reason = (uint8_t)SafetyOwnershipGate_GetReason(
              EXECUTION_OWNER_MANUAL_REMOTE);
#if BLADE_MOTOR_DRIVER_USED == BLADE_MOTOR_DRIVER_PWM
          g_exp3_pwm_diag.pwm_compare = TIM2->CCR2;
#else
          g_exp3_pwm_diag.pwm_compare = 0U;
#endif
          exp3_board_publish_pwm_diag(&g_exp3_pwm_diag);
#if MOWER_BLADE_OK_ENABLED
          /* Atomic single word: Motion heartbeat + actual permitted command/gear.
           * It is a display snapshot, never a source of authorization. */
          {
            ExecutionOwner_t blade_owner = Ctrl_Mode == 2U ? EXECUTION_OWNER_API : EXECUTION_OWNER_MANUAL_REMOTE;
            bool enabled = blade_command > 0.0f && SafetyOwnershipGate_IsOwnerPermitted(blade_owner);
            uint16_t gear = enabled ? (uint16_t)rc_cmd.blade_gear : 0U;
#if MOWER_CH8_CONTROL_ENABLED
            if (enabled && Ctrl_Mode == CONTROL_MODE_API_RUN) gear = g_control_source.command.blade;
#endif
            g_blade_ok_runtime_word = (uint16_t)(((HAL_GetTick()/100U & 0xFFFU)<<4) |
                8U | (enabled ? 1U : 0U) | ((gear & 3U)<<1));
          }
#endif
#endif
#if BLADE_HIL_UART_DEBUG_ENABLED
          if (Ctrl_Mode == 0)
          {
            TraceBladeHil(&rc_cmd, &blade_input, previous_blade_state,
                          previous_consumed_event, TIM2->CCR2);
          }
#endif
#else
          bool blade_allowed = (Ctrl_Mode == 2 || (Ctrl_Mode == 0 && g_app.lock == 0));

          if (blade_allowed)
          {
            switch (g_app.knob_blade)
            {
            case 1:
              g_app.receiver_status[STATUS_INDEX_BLADE_SPEED] = 1;
              blade_command = BLADE_SPEED_LEVEL_1;
              break;
            case 2:
              g_app.receiver_status[STATUS_INDEX_BLADE_SPEED] = 2;
              blade_command = BLADE_SPEED_LEVEL_2;
              break;
            case 3:
              g_app.receiver_status[STATUS_INDEX_BLADE_SPEED] = 3;
              blade_command = BLADE_SPEED_LEVEL_3;
              break;
            default:
              blade_command = BLADE_SPEED_OFF;
              break;
            }
          }

#if MOWER_BLADE_OK_ENABLED
          if (Ctrl_Mode != 0) {
            Exp3PwmEvent ignored;
            if (exp3_board_take_pwm_event(&ignored)) exp3_board_complete_pwm_event(&ignored, false);
            BladeManualControl_Reset(&g_blade_manual_control);
          }
#endif
          BladeMotor_SetSpeedForOwner((Ctrl_Mode == 2) ? EXECUTION_OWNER_API :
                                                           EXECUTION_OWNER_MANUAL_REMOTE,
                                      blade_command);
#endif
        }
        // ============================================================
        //      <<<--- 草袋开合切换逻辑 (新增) ---<<<
        // ============================================================
        // 静态变量用于边沿检测，防止长按导致反复翻转
#if REMOTE_BACKEND_A28_E34
        static uint8_t bag_toggle_lock = 0;

        if (g_app.key[KEY_INDEX_GEAR_1] == 1 && is_grass_connected == 1) // 假设返回1表示按键按下
        {
          if (bag_toggle_lock == 0)
          {
            bag_toggle_lock = 1; // 上锁

            // 触发底层草袋翻转动作
            Lifter_ToggleGrassBag();

            // 可选：打印提示音或日志
            // Serial_Printf(SERIAL_PORT_2, "[App] Toggle Grass Bag Triggered.\r\n");
          }
        }
        else
        {
          bag_toggle_lock = 0; // 松开后解锁，为下一次触发做准备
        }

#endif

#if !MOWER_CH8_CONTROL_ENABLED
        // 1. 处理刀盘初始化触发
        if (g_app.trigger_blade_init == 1)
        {
          Lifter_User_Init();           // 执行归位动作
          g_app.trigger_blade_init = 0; // 【关键】执行完立即清零，等待下次脉冲
                                        // Serial_Printf(SERIAL_PORT_2, "[Motion] Executed Blade Init from Context\r\n");
        }
        // ============================================================
        //      <<<---  推杆高度控制 (旋钮位置控制版) ---<<<
        // ============================================================
        // 只有当旋钮数值发生变化时，才更新目标高度
        if (g_app.knob_height != last_height_knob)
        {
          Lifter_SetTargetLevel(g_app.knob_height);
          last_height_knob = g_app.knob_height;
        }

#endif
        // ============================================================
        //      <<<--- 超声波避障计算 ---<<<
        // ============================================================
        float target_speed = g_app.user_set_speed;

        // 只有在使能开启时，才执行避障逻辑
        if (g_app.cfg_ultrasonic_en == 1)
        {
          // 找出 4 个探头中的最小距离
          float front_min = (g_app.d2 < g_app.d3) ? g_app.d2 : g_app.d3;
          float side_min = (g_app.d1 < g_app.d4) ? g_app.d1 : g_app.d4;
          float min_dist = (front_min < side_min) ? front_min : side_min;

          float us_speed_limit = target_speed; // 默认不限速

          // --- 阶梯式限速逻辑 ---
          if (min_dist <= 50.0f)
          {
            us_speed_limit = MOWER_UC_1_MAX_SPEED; // 正式遥控的近障低速移车由末端适配器处理
          }
          else if (min_dist <= 100.0f)
          {
            us_speed_limit = MOWER_UC_2_MAX_SPEED; // 逼近距离：中速限制
          }
          else if (min_dist <= 150.0f)
          {
            us_speed_limit = MOWER_UC_3_MAX_SPEED; // 预警距离：高速限制
          }

          // 如果当前用户的推杆目标速度大于雷达允许的上限，则强行压低
          if (target_speed > us_speed_limit)
          {
            target_speed = us_speed_limit;
          }
        }

        // ============================================================
        //      <<<---  速度平滑 (Ramp) ---<<<
        // ============================================================
        // 直接对 target_speed 进行平滑追踪即可
        if (g_app.current_ramped_speed < target_speed)
        {
          g_app.current_ramped_speed += SPEED_RAMP_UP_STEP;
          if (g_app.current_ramped_speed > target_speed)
            g_app.current_ramped_speed = target_speed;
        }
        else if (g_app.current_ramped_speed > target_speed)
        {
          g_app.current_ramped_speed -= SPEED_RAMP_DOWN_STEP;
          if (g_app.current_ramped_speed < target_speed)
            g_app.current_ramped_speed = target_speed;
        }

        // 更新全局 speed 变量，供 MotionControl_Update 使用
        g_app.speed = g_app.current_ramped_speed;
      }

      // ============================================================
      //      <<<--- B. 执行控制 (使用映射后的变量) ---<<<
      // ============================================================

      if (Cruise_GetState() != CRUISE_OFF)
      {
        // 【修改】将映射后的摇杆值传给巡航模块
        Cruise_Process(mapped_throttle, mapped_steering);
      }
      else
      {
        // 【修改】将映射后的摇杆值传给手动底盘控制模块
        Control_Update();
      }
    }
    AppImu_RecordCycle(&g_app.imu, motion_start_ms, HAL_GetTick());
  }
  /* USER CODE END StartTask_Motion */
}

// 辅助函数：启动通信接口
void System_Start_Comm(void)
{
  RemoteBackendClock_t clock = {0};

  RemoteBackend_Init(clock);
  RemoteBackend_Start();

  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
  DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

#if BLADE_HIL_UART_DEBUG_ENABLED
typedef struct
{
  bool initialized;
  bool link_fresh;
  bool stable_online;
  bool run_permitted;
  ExecutionOwner_t owner;
  SafetyOwnershipGateReason_t gate_reason;
  uint16_t ch4_raw;
  BladeCh4Position_t ch4_position;
  bool center_baseline;
  BladeManualState_t blade_state;
  uint32_t request_sequence;
  bool request_active;
  uint16_t ch6_raw;
  bool ch6_baseline;
  uint32_t event_sequence;
  bool event_available;
  uint16_t ch7_raw;
  bool fresh_gear;
  uint32_t commanded_speed_centi;
  uint32_t command_sequence;
  uint32_t invalidation_sequence;
  uint32_t compare;
  const char *block_reason;
  BladeConfirmCh6Position_t ch6_candidate;
  uint8_t ch6_candidate_count;
  uint32_t ch6_event_request_sequence;
} BladeHilTraceState_t;

static BladeHilTraceState_t g_blade_hil_trace;

static const char *BladeHil_StateName(BladeManualState_t state)
{
  switch (state)
  {
  case BLADE_STATE_IDLE: return "IDLE";
  case BLADE_STATE_START_CONFIRM_PENDING: return "PENDING";
  case BLADE_STATE_RUNNING: return "RUNNING";
  case BLADE_STATE_STOPPING: return "STOPPING";
  default: return "UNKNOWN";
  }
}

static const char *BladeHil_Ch4Name(BladeCh4Position_t position)
{
  switch (position)
  {
  case BLADE_CH4_POS_CENTER: return "CENTER";
  case BLADE_CH4_POS_START: return "START";
  case BLADE_CH4_POS_OTHER: return "OTHER";
  default: return "UNKNOWN";
  }
}

static const char *BladeHil_GateName(SafetyOwnershipGateReason_t reason)
{
  switch (reason)
  {
  case SAFETY_GATE_PERMIT: return "PERMIT";
  case SAFETY_GATE_REJECT_NOT_INITIALIZED: return "NOT_INITIALIZED";
  case SAFETY_GATE_REJECT_PHYSICAL: return "PHYSICAL";
  case SAFETY_GATE_REJECT_SOFTWARE_LOCK: return "SOFTWARE_LOCK";
  case SAFETY_GATE_REJECT_REMOTE_LATCH: return "REMOTE_LATCH";
  case SAFETY_GATE_REJECT_LINK: return "NO_LINK";
  case SAFETY_GATE_REJECT_RUN_PERMISSION: return "RUN_NOT_PERMITTED";
  case SAFETY_GATE_REJECT_OWNER: return "OWNER";
  case SAFETY_GATE_REJECT_STALE_COMMAND: return "COMMAND_INVALIDATED";
  default: return "UNKNOWN";
  }
}

static const char *BladeHil_BlockReason(const RemoteCommand_t *command,
                                        const BladeManualControlInput_t *input,
                                        BladeCh4Position_t ch4_position,
                                        SafetyOwnershipGateReason_t gate_reason)
{
  if (!command->link_fresh) return "NO_LINK";
  if (!command->stable_online) return "NOT_STABLE";
  if (!command->run_permitted) return "RUN_NOT_PERMITTED";
  if (input->selected_owner != EXECUTION_OWNER_MANUAL_REMOTE) return "OWNER";
  if (gate_reason != SAFETY_GATE_PERMIT) return "GATE_REJECT";
  if (input->command_invalidation_sequence != g_blade_manual_control.last_invalidation_sequence)
    return "COMMAND_INVALIDATED";
  if (!g_blade_manual_control.center_baseline_observed) return "NO_CENTER_BASELINE";
  if (g_blade_manual_control.state == BLADE_STATE_IDLE) return "WAITING_START_EDGE";
  if (g_blade_manual_control.state == BLADE_STATE_START_CONFIRM_PENDING)
    return "WAITING_CONFIRM";
  if ((g_blade_manual_control.state == BLADE_STATE_RUNNING) &&
      !g_blade_manual_control.fresh_gear_received) return "WAITING_NEW_CH7";
  if ((g_blade_manual_control.state == BLADE_STATE_RUNNING) &&
      (g_blade_manual_control.commanded_speed <= 0.0f)) return "CH7_ZERO";
  (void)ch4_position;
  return "NONE";
}

static void TraceBladeHil(const RemoteCommand_t *command,
                          const BladeManualControlInput_t *input,
                          BladeManualState_t previous_state,
                          uint32_t previous_event_sequence,
                          uint32_t compare)
{
  BladeConfirmCh6Diagnostics_t ch6_diagnostics;
  memset(&ch6_diagnostics, 0, sizeof(ch6_diagnostics));
  RemoteBackend_GetBladeConfirmDiagnostics(&ch6_diagnostics);
  BladeCh4Position_t ch4_position = BladeManualControl_ClassifyCh4(
      &g_blade_manual_control.config, input->ch4_raw);
  SafetyOwnershipGateReason_t gate_reason =
      SafetyOwnershipGate_GetReason(EXECUTION_OWNER_MANUAL_REMOTE);
  bool ch6_baseline = command->blade_confirm_configured &&
                      (command->blade_confirm_raw >= REMOTE_BLADE_CONFIRM_LOW_US - REMOTE_BLADE_CONFIRM_TOLERANCE_US) &&
                      (command->blade_confirm_raw <= REMOTE_BLADE_CONFIRM_LOW_US + REMOTE_BLADE_CONFIRM_TOLERANCE_US);
  const char *block_reason = BladeHil_BlockReason(command, input, ch4_position, gate_reason);
  uint32_t speed_centi = (uint32_t)(g_blade_manual_control.commanded_speed * 100.0f + 0.5f);

  if (!g_blade_hil_trace.initialized ||
      g_blade_hil_trace.link_fresh != command->link_fresh ||
      g_blade_hil_trace.stable_online != command->stable_online ||
      g_blade_hil_trace.run_permitted != command->run_permitted ||
      g_blade_hil_trace.owner != input->selected_owner ||
      g_blade_hil_trace.gate_reason != gate_reason ||
      g_blade_hil_trace.invalidation_sequence != input->command_invalidation_sequence)
  {
    BladeHilDebug_Printf("[BLD] LINK fresh=%u stable=%u run=%u owner=%u gate=%s cmd_seq=%lu invalid_seq=%lu\r\n",
                        command->link_fresh, command->stable_online, command->run_permitted,
                        (unsigned)input->selected_owner, BladeHil_GateName(gate_reason),
                        (unsigned long)command->frame_sequence,
                        (unsigned long)input->command_invalidation_sequence);
  }
  if (!g_blade_hil_trace.initialized || g_blade_hil_trace.ch4_raw != input->ch4_raw ||
      g_blade_hil_trace.ch4_position != ch4_position ||
      g_blade_hil_trace.center_baseline != g_blade_manual_control.center_baseline_observed)
  {
    BladeHilDebug_Printf("[BLD] CH4=%u pos=%s center_base=%u\r\n", input->ch4_raw,
                        BladeHil_Ch4Name(ch4_position),
                        g_blade_manual_control.center_baseline_observed);
  }
  if (!g_blade_hil_trace.initialized || previous_state != g_blade_manual_control.state ||
      g_blade_hil_trace.request_sequence != g_blade_manual_control.request_sequence ||
      g_blade_hil_trace.request_active != g_blade_manual_control.request_active)
  {
    BladeHilDebug_Printf("[BLD] STATE %s -> %s req=%lu active=%u\r\n",
                        BladeHil_StateName(previous_state),
                        BladeHil_StateName(g_blade_manual_control.state),
                        (unsigned long)g_blade_manual_control.request_sequence,
                        g_blade_manual_control.request_active);
  }
  if (!g_blade_hil_trace.initialized || g_blade_hil_trace.ch6_raw != command->blade_confirm_raw ||
      g_blade_hil_trace.ch6_baseline != ch6_baseline ||
      g_blade_hil_trace.event_sequence != command->confirm_event_sequence ||
      g_blade_hil_trace.event_available != command->has_confirm_event)
  {
    BladeHilDebug_Printf("[BLD] CH6=%u baseline=%u event=%lu available=%u\r\n",
                        command->blade_confirm_raw, ch6_baseline,
                        (unsigned long)command->confirm_event_sequence,
                        command->has_confirm_event);
  }
  if ((!g_blade_hil_trace.initialized ||
       g_blade_hil_trace.ch6_candidate != ch6_diagnostics.candidate_position ||
       g_blade_hil_trace.ch6_candidate_count != ch6_diagnostics.candidate_count) &&
      (ch6_diagnostics.candidate_count < ch6_diagnostics.confirm_frames ||
       g_blade_hil_trace.ch6_candidate_count < ch6_diagnostics.confirm_frames))
  {
    BladeHilDebug_Printf("[BLD] CH6 DEBOUNCE raw=%u candidate=%u count=%u/%u\r\n",
                        ch6_diagnostics.raw,
                        (unsigned)ch6_diagnostics.candidate_position,
                        ch6_diagnostics.candidate_count,
                        ch6_diagnostics.confirm_frames);
  }
  if ((!g_blade_hil_trace.initialized ||
       g_blade_hil_trace.event_sequence != ch6_diagnostics.event_sequence) &&
      ch6_diagnostics.event_sequence != 0U)
  {
    BladeHilDebug_Printf("[BLD] CH6 EVENT generated seq=%lu req=%lu\r\n",
                        (unsigned long)ch6_diagnostics.event_sequence,
                        (unsigned long)ch6_diagnostics.event_request_sequence);
  }
  if (!g_blade_hil_trace.initialized ||
      g_blade_hil_trace.event_available != command->has_confirm_event ||
      g_blade_hil_trace.event_sequence != command->confirm_event_sequence)
  {
    BladeHilDebug_Printf("[BLD] REMOTE confirm_available=%u seq=%lu\r\n",
                        command->has_confirm_event,
                        (unsigned long)command->confirm_event_sequence);
  }
  if (input->has_confirm_event &&
      (!g_blade_hil_trace.initialized ||
       g_blade_hil_trace.event_sequence != input->confirm_event.event_sequence))
  {
    const char *decision = "REJECT";
    const char *reason = "CONFIRM_STALE";
    BladeHilDebug_Printf("[BLD] CONFIRM received req=%lu event=%lu\r\n",
                        (unsigned long)input->confirm_event.request_sequence,
                        (unsigned long)input->confirm_event.event_sequence);
    if (g_blade_manual_control.last_consumed_event_sequence ==
        input->confirm_event.event_sequence)
    {
      decision = "ACCEPT";
      reason = "NONE";
    }
    else if (input->confirm_event.request_sequence !=
             g_blade_manual_control.request_sequence)
    {
      reason = "CONFIRM_MISMATCH";
    }
    else if (input->confirm_event.event_sequence <=
                 g_blade_manual_control.baseline_event_sequence ||
             input->confirm_event.event_sequence <= previous_event_sequence)
    {
      reason = "CONFIRM_STALE";
    }
    BladeHilDebug_Printf("[BLD] CONFIRM req=%lu event=%lu %s reason=%s\r\n",
                        (unsigned long)input->confirm_event.request_sequence,
                        (unsigned long)input->confirm_event.event_sequence,
                        decision, reason);
  }
  if (!g_blade_hil_trace.initialized || g_blade_hil_trace.ch7_raw != input->ch7_raw ||
      g_blade_hil_trace.fresh_gear != g_blade_manual_control.fresh_gear_received ||
      g_blade_hil_trace.commanded_speed_centi != speed_centi ||
      g_blade_hil_trace.compare != compare)
  {
    BladeHilDebug_Printf("[BLD] CH7=%u fresh=%u cmd=%lu.%02lu CCR2=%lu\r\n",
                        input->ch7_raw, g_blade_manual_control.fresh_gear_received,
                        (unsigned long)(speed_centi / 100U),
                        (unsigned long)(speed_centi % 100U), (unsigned long)compare);
  }
  if (!g_blade_hil_trace.initialized || strcmp(g_blade_hil_trace.block_reason, block_reason) != 0)
  {
    BladeHilDebug_Printf("[BLD] BLOCK=%s\r\n", block_reason);
  }

  g_blade_hil_trace = (BladeHilTraceState_t){true, command->link_fresh,
      command->stable_online, command->run_permitted, input->selected_owner,
      gate_reason, input->ch4_raw, ch4_position,
      g_blade_manual_control.center_baseline_observed, g_blade_manual_control.state,
      g_blade_manual_control.request_sequence, g_blade_manual_control.request_active,
      command->blade_confirm_raw, ch6_baseline, command->confirm_event_sequence,
      command->has_confirm_event, input->ch7_raw,
      g_blade_manual_control.fresh_gear_received, speed_centi,
      command->frame_sequence, input->command_invalidation_sequence, compare, block_reason,
      ch6_diagnostics.candidate_position, ch6_diagnostics.candidate_count,
      ch6_diagnostics.event_request_sequence};
}
#endif

#if MOWER_BLADE_OK_ENABLED
static void RefreshRemoteIntent(uint32_t now_ms, const RemoteCommand_t *command,
                                RemoteSafetyInput_t safety)
{
  bool unlock = g_app.lock != 0U || command->remote_recoverable_latched || safety.physical_latched;
  unsigned phase = MOWER_AUTH_CH4;
  uint32_t request = command->command_invalidation_sequence;
  bool center = command->blade_start_raw >= 1400U && command->blade_start_raw <= 1600U;
  if (!command->connected || !command->link_fresh || !command->stable_online || !g_exp3_hil.bound)
    phase = MOWER_AUTH_INIT;
  else if (Ctrl_Mode != 0U
#if MOWER_CH8_CONTROL_ENABLED
           || (unlock && !ControlSource_CanUnlock(&g_control_source))
#endif
          ) phase = MOWER_AUTH_OWNER;
  else if (safety.emergency_active || safety.collision_active || safety.tilt_active)
    phase = MOWER_AUTH_SAFETY;
  else if (unlock) {
    unsigned reason = RemoteBackend_UnlockBlockReason();
    if (reason) phase = reason == 8U ? MOWER_AUTH_INIT : reason;
    else if (command->authorization_state == REMOTE_AUTH_WAIT_OK) phase = MOWER_AUTH_CONFIRM;
    else if (center && command->authorization_state == REMOTE_AUTH_STOPPED_LATCHED)
      phase = MOWER_AUTH_CENTER;
  } else if (g_app.battery.blade_inhibited) phase = MOWER_AUTH_LOW;
  else if (!command->run_permitted || safety.physical_latched) phase = MOWER_AUTH_SAFETY;
  else {
    request = BladeManualControl_GetRequestSequence(&g_blade_manual_control);
    if (BladeManualControl_GetState(&g_blade_manual_control) == BLADE_STATE_START_CONFIRM_PENDING &&
        command->blade_start_raw >= 900U && command->blade_start_raw <= 1100U)
      phase = MOWER_AUTH_CONFIRM;
    else if (center && BladeManualControl_IsCenterBaselineObserved(&g_blade_manual_control))
      phase = MOWER_AUTH_CENTER;
  }
  (void)exp3_board_update_intent(phase, unlock, request, now_ms);
}

static void RecordUnlockDecision(const Exp3PwmEvent *event, const RemoteCommand_t *command, bool accepted)
{
  g_exp3_pwm_diag.action = event->message.action;
  g_exp3_pwm_diag.request = event->message.request;
  g_exp3_pwm_diag.generation = event->message.generation;
  g_exp3_pwm_diag.ch4_epoch = g_exp3_hil.token;
  g_exp3_pwm_diag.pending_sequence = g_exp3_hil.token_request;
  g_exp3_pwm_diag.ch4_raw = command->blade_start_raw;
  g_exp3_pwm_diag.steering_raw = command->channels[0];
  g_exp3_pwm_diag.throttle_raw = command->channels[1];
  g_exp3_pwm_diag.authority = g_exp3_hil.authority;
  g_exp3_pwm_diag.result_status = accepted ? EXP3_ACCEPTED : EXP3_UNKNOWN;
  g_exp3_pwm_diag.decision_reason = accepted ? 0U :
      event->message.controller != g_exp3_hil.controller || event->message.hmi != g_exp3_hil.hmi ? 1U :
      event->message.generation != g_exp3_hil.token ? 2U : Ctrl_Mode != 0U ? 5U :
      g_exp3_hil.intent_reason ? g_exp3_hil.intent_reason : 4U;
  if (event->kind == EXP3_PWM_CONFIRM) {
    if (accepted) ++g_exp3_pwm_diag.confirm_count;
    else ++g_exp3_pwm_diag.reject_count;
  }
  exp3_board_publish_pwm_diag(&g_exp3_pwm_diag);
}

static void DispatchRemoteConfirmation(uint32_t now_ms, RemoteSafetyInput_t safety,
                                       RemoteCommand_t *command)
{
  /* Locked chassis must still consume confirmations. Motion owns permission. */
  if (g_motion_blade_event_ready &&
      (Ctrl_Mode != 0U || !command->run_permitted || safety.physical_latched)) {
    exp3_board_complete_pwm_event(&g_motion_blade_event, false);
    g_motion_blade_event_ready = false;
  }
  Exp3PwmEvent event;
  static uint8_t previous_mode;
  if (Ctrl_Mode != previous_mode) RemoteBackend_CancelUnlock();
  previous_mode = Ctrl_Mode;
  if (exp3_board_take_pwm_event(&event)) {
    bool refresh = false;
    if (event.message.kind == 0U) {
      g_motion_blade_event_ready = false;
      RemoteBackend_RevokeAuthorization();
      BladeManualControl_Reset(&g_blade_manual_control);
      refresh = true;
    }
    else if (event.message.context == EXP3_UNLOCK_CONTEXT) {
      bool identity = event.message.controller == g_exp3_hil.controller &&
          event.message.hmi == g_exp3_hil.hmi &&
          event.message.target == EXP3_UNLOCK_TARGET;
      bool current = identity &&
          event.message.generation == exp3_board_unlock_epoch();
      bool accepted = false;
      if (event.kind == EXP3_PWM_CANCEL) {
        if (current) RemoteBackend_CancelUnlock();
        accepted = identity; /* An obsolete Cancel drains without touching a newer request. */
      }
      else if (Ctrl_Mode == 0U &&
#if MOWER_CH8_CONTROL_ENABLED
               ControlSource_CanUnlock(&g_control_source) &&
#endif
               exp3_board_check_intent(&event.message, now_ms)) {
        accepted = RemoteBackend_ConfirmUnlock();
        if (!accepted) g_exp3_hil.intent_reason = 4U;
      }
      else if (current) RemoteBackend_CancelUnlock();
      RecordUnlockDecision(&event, command, accepted);
      exp3_board_complete_pwm_event(&event, accepted);
      refresh = true;
    }
    else if (event.message.context == EXP3_PWM_CONTEXT && Ctrl_Mode == 0U &&
             command->run_permitted && !safety.physical_latched &&
             (!g_app.battery.blade_inhibited || event.kind == EXP3_PWM_CANCEL) &&
             (event.kind == EXP3_PWM_CANCEL || exp3_board_check_intent(&event.message, now_ms))) {
      g_motion_blade_event = event;
      g_motion_blade_event_ready = true;
    }
    else exp3_board_complete_pwm_event(&event, event.kind == EXP3_PWM_CANCEL);
    if (refresh) {
      RemoteBackend_Advance(now_ms, safety);
      (void)RemoteBackend_GetCommand(command);
    }
  }
}
#endif

static void RefreshBatteryMonitor(uint32_t now_ms)
{
  AXEBMS_Data raw = {0};
  uint32_t tick = 0U;
  bool valid = false;
  BatterySample_t sample = {0};
  if (AXEBMS_RS485_ReadTelemetry(&my_bms, &raw, &tick, &valid)) {
    sample.sample_ms = tick; sample.valid = valid;
    sample.pack_cv = raw.Voltage; sample.current_da = raw.CurCadc;
    sample.min_cell_mv = raw.Vmin; sample.max_cell_mv = raw.Vmax;
    sample.cell_numbers = raw.VmaxminNo; sample.soc_percent = raw.RSOC;
    sample.fcc_cah = raw.FCC; sample.rc_cah = raw.RC;
    sample.max_temp_dc = raw.Tmax; sample.min_temp_dc = raw.Tmin;
    /* Before the first response, a zero-initialized driver is not a sample. */
    BatteryMonitor_Update(&g_app.battery, valid || raw.Voltage != 0U ? &sample : NULL, now_ms);
  } else {
    BatteryMonitor_Update(&g_app.battery, NULL, now_ms);
  }
}

static void ApplyBatteryAuthorization(void)
{
  SafetyOwnershipGate_SetBatteryPolicy(g_app.battery.stop_required,
      g_app.battery.blade_inhibited);
  if (g_app.battery.blade_inhibited) {
    BladeMotor_SetSpeed(BLADE_SPEED_OFF);
#if REMOTE_BACKEND_FLYSKY_IBUS
    BladeManualControl_Reset(&g_blade_manual_control);
#endif
#if MOWER_BLADE_OK_ENABLED
    if (g_motion_blade_event_ready) {
      exp3_board_complete_pwm_event(&g_motion_blade_event,
          g_motion_blade_event.kind == EXP3_PWM_CANCEL);
      g_motion_blade_event_ready = false;
    }
#endif
  }
}

/* Capture the first manual-permission falling edge of each authorized episode.
 * No printing, allocation or waiting occurs in this 100Hz path. */
static void RecordRemoteStop(const RemoteCommand_t *command,
                             const RemoteSafetyInput_t *safety,
                             bool permitted, SafetyOwnershipGateReason_t reason,
                             uint32_t now_ms)
{
  RemoteStopDiagnostics_t *diag = &g_app.remote_stop_diag;
  if (permitted) {
    if (!diag->armed) {
      diag->authorized_ms = now_ms;
      diag->authorized_frame_sequence = command->frame_sequence;
      diag->authorized_timeout_sequence = command->timeout_sequence;
      diag->authorized_ch5_stop_sequence = command->ch5_stop_sequence;
      RemoteBackend_GetRxDiagnostics(&diag->rx_at_authorization);
      diag->armed = 1U;
    }
    return;
  }
  if (!diag->armed) return;
  diag->write_sequence++;
  __DMB();
  diag->armed = 0U;
  diag->captured_ms = now_ms;
  diag->gate_reason = (uint32_t)reason;
  diag->authorization_state = (uint32_t)command->authorization_state;
  diag->latch_reason = (uint32_t)command->recoverable_latch_reason;
  diag->last_valid_ms = command->last_valid_ms;
  diag->link_age_ms = now_ms - command->last_valid_ms;
  diag->frame_sequence = command->frame_sequence;
  diag->timeout_sequence = command->timeout_sequence;
  diag->ch5_stop_sequence = command->ch5_stop_sequence;
  diag->invalidation_sequence = command->command_invalidation_sequence;
  diag->control_mode = Ctrl_Mode;
  diag->report_state = g_app.g_system_report_state;
  diag->input_flags =
      ((uint32_t)command->connected << 0) |
      ((uint32_t)command->link_fresh << 1) |
      ((uint32_t)command->stable_online << 2) |
      ((uint32_t)command->timeout_latched << 3) |
      ((uint32_t)RemoteCommand_TimeoutStopActive(command) << 4) |
      ((uint32_t)command->remote_recoverable_latched << 5) |
      ((uint32_t)command->run_permitted << 6) |
      ((uint32_t)(g_app.lock != 0U) << 7) |
      ((uint32_t)(g_app.physical_safety_latched != 0U) << 8) |
      ((uint32_t)safety->physical_latched << 9) |
      ((uint32_t)safety->emergency_active << 10) |
      ((uint32_t)safety->collision_active << 11) |
      ((uint32_t)safety->tilt_active << 12) |
      ((uint32_t)(g_app.g_collision_latched != 0U) << 13) |
      ((uint32_t)(g_app.cfg_collision_en != 0U) << 14) |
      ((uint32_t)(g_app.cfg_tilt_sensor_en != 0U) << 15);
  diag->raw_gpiod = GPIOD->IDR;
  diag->requested_height_level = g_app.knob_height;
  diag->remote_height_level = command->height_level;
  diag->lifter_pwm_ch3 = __HAL_TIM_GET_COMPARE(&htim3, TIM_CHANNEL_3);
  diag->lifter_pwm_ch4 = __HAL_TIM_GET_COMPARE(&htim3, TIM_CHANNEL_4);
  diag->lifter_pwm_period = __HAL_TIM_GET_AUTORELOAD(&htim3);
  diag->pitch = imu_data.pitch;
  diag->roll = imu_data.roll;
  memcpy(diag->channels, command->channels, sizeof(diag->channels));
  RemoteBackend_GetRxDiagnostics(&diag->rx);
  if (diag->event_count != UINT32_MAX) ++diag->event_count;
  diag->valid = 1U;
  __DMB();
  diag->write_sequence++;
}

#if MOWER_CH8_CONTROL_ENABLED
static void RefreshControlSource(uint32_t now_ms, RemoteCommand_t *command, bool available)
{
  chassis_control_read_host_snapshot(&g_host_snapshot);
  now_ms = HAL_GetTick(); /* Compare arrival times after copying the publisher. */
  ControlSourceInput_t input = {
      now_ms, command->frame_sequence, command->last_valid_ms,
      command->channels[7], command->channels[0], command->channels[1],
      available && command->connected && command->link_fresh && command->stable_online,
      command->run_permitted && !g_app.lock && !g_app.physical_safety_latched,
      command->control_source_events};
  ControlSource_Advance(&g_control_source, &input, &g_host_snapshot);
  Ctrl_Mode = g_control_source.mode;
  api_lockout = g_control_source.takeover;
  last_host_cmd_tick = g_host_snapshot.valid ? g_host_snapshot.received_at_ms : 0U;
  if (g_control_source.stop) RemoteBackend_CancelUnlock();
  if (g_control_source.revoke) {
    RemoteBackend_RevokeAuthorization();
    (void)RemoteBackend_GetCommand(command);
  }
}

static void ApplyControlSourceActuators(void)
{
  static bool height_baseline;
  static uint8_t height_level;
  static uint32_t applied_host_sequence;
  bool manual = g_control_source.remote_ready &&
      SafetyOwnershipGate_IsOwnerPermitted(EXECUTION_OWNER_MANUAL_REMOTE);
  bool api = g_control_source.api_ready &&
      SafetyOwnershipGate_IsOwnerPermitted(EXECUTION_OWNER_API);
  bool bag_connected = HAL_GPIO_ReadPin(GPIOD, GPIO_PIN_10) == GPIO_PIN_RESET;
  RemoteCommand_t command = {0};
  GrassBagTarget_t bag_target = GRASS_BAG_TARGET_UNKNOWN;
  (void)RemoteBackend_GetCommand(&command);
  Lifter_SetHeightPermission(manual || api);
  Lifter_SetGrassBagPermission(bag_connected && (manual || api));
  if (!manual) height_baseline = false;
  if (manual) {
    if (height_baseline && command.height_level != height_level)
      Lifter_SetTargetLevel(command.height_level);
    height_level = command.height_level;
    height_baseline = true;
  }
  if (RemoteBackend_AdvanceGrassBag(manual && bag_connected, &bag_target))
    Lifter_SetGrassBagTarget(bag_target == GRASS_BAG_TARGET_OPEN);
  if (api && g_control_source.command.sequence != applied_host_sequence) {
    const HostControlSnapshot_t *host = &g_control_source.command;
    applied_host_sequence = host->sequence;
    chassis_control_apply_host_snapshot(host);
    g_app.knob_height = host->height;
    g_app.knob_blade = host->blade;
    Lifter_SetTargetLevel(host->height);
    if (bag_connected) Lifter_SetGrassBagTarget(host->bag);
  }
}
#endif

static void RefreshSafetyOwnershipGate(void)
{
  RemoteCommand_t command = {0};
  RemoteSafetyInput_t safety = {
      g_app.physical_safety_latched != 0U,
      VehicleEmergencyActive(),
      (g_app.cfg_collision_en == 1U) &&
          (HAL_GPIO_ReadPin(GPIOD, GPIO_PIN_0) == GPIO_PIN_RESET),
      (g_app.cfg_tilt_sensor_en == 1U) &&
          ((fabsf(imu_data.pitch) > 15.0f) ||
           (fabsf(imu_data.roll) > 40.0f))};
  uint32_t now_ms = HAL_GetTick();
  bool command_available;
  bool manual_run_permitted;
  SafetyOwnershipGateInput_t input;

  RefreshBatteryMonitor(now_ms);
  RemoteBackend_Advance(now_ms, safety);
  command_available = RemoteBackend_GetCommand(&command);
#if MOWER_CH8_CONTROL_ENABLED
  RefreshControlSource(now_ms, &command, command_available);
  now_ms = HAL_GetTick(); /* CANRx may have preempted before the snapshot copy. */
#endif
  /* Dispatch may advance again for a duplicate/Cancel on this same frame. */
  safety.physical_latched = g_app.physical_safety_latched != 0U;
#if MOWER_BLADE_OK_ENABLED
  RefreshRemoteIntent(now_ms, &command, safety);
  DispatchRemoteConfirmation(now_ms, safety, &command);
#endif
  ApplyBatteryAuthorization();
  /* Command application may have cleared the physical latch this tick. */
  safety.physical_latched = g_app.physical_safety_latched != 0U;
  manual_run_permitted = command.run_permitted;
  bool api_run = Ctrl_Mode == 2U;
  bool api_fresh = (uint32_t)(now_ms - last_host_cmd_tick) < API_TIMEOUT_MS;
  bool owner_run_permitted = manual_run_permitted &&
      (Ctrl_Mode == 0U || (api_run && api_fresh));
#if MOWER_CH8_CONTROL_ENABLED
  owner_run_permitted = manual_run_permitted &&
      (api_run ? g_control_source.api_ready : g_control_source.remote_ready);
#endif
  ExecutionOwner_t owner = EXECUTION_OWNER_NONE;
  if (owner_run_permitted)
  {
    owner = api_run ? EXECUTION_OWNER_API : EXECUTION_OWNER_MANUAL_REMOTE;
  }
  /* API keeps the existing remote permission and all lock/latch boundaries.
   * Its command freshness comes from CAN, not the unrelated RC frame stream. */
  input = (SafetyOwnershipGateInput_t){
      g_app.physical_safety_latched != 0U,
      g_app.lock != 0U,
      command.remote_recoverable_latched,
      command_available && command.connected && command.link_fresh && command.stable_online &&
          (!api_run || api_fresh),
      owner_run_permitted,
      owner,
      api_run ? last_host_cmd_tick : command.frame_sequence,
      command.command_invalidation_sequence};
#if MOWER_CH8_CONTROL_ENABLED
  input.command_sequence = api_run ? g_host_snapshot.sequence : command.frame_sequence;
  input.command_invalidation_sequence += g_control_source.invalidation_sequence;
#endif

  SafetyOwnershipGate_Update(&input);
  RecordRemoteStop(&command, &safety,
      SafetyOwnershipGate_IsOwnerPermitted(EXECUTION_OWNER_MANUAL_REMOTE),
      SafetyOwnershipGate_GetReason(EXECUTION_OWNER_MANUAL_REMOTE), HAL_GetTick());
#if MOWER_BLADE_OK_ENABLED
  /* Locked/faulted cycles skip the normal blade branch. Keep a live OFF
   * snapshot so the HMI can request unlock; this word grants no permission. */
  if (!SafetyOwnershipGate_IsOwnerPermitted(EXECUTION_OWNER_MANUAL_REMOTE) &&
      !SafetyOwnershipGate_IsOwnerPermitted(EXECUTION_OWNER_API))
  {
    g_blade_ok_runtime_word = (uint16_t)(((now_ms / 100U & 0xFFFU) << 4) | 8U);
  }
#endif
#if MOWER_BLADE_OK_ENABLED
  RefreshRemoteIntent(now_ms, &command, safety);
#endif
  RefreshTelemetrySnapshot(&command, &safety, command_available, now_ms);
}

static void RefreshTelemetrySnapshot(const RemoteCommand_t *command,
                                     const RemoteSafetyInput_t *safety,
                                     bool command_available,
                                     uint32_t now_ms)
{
  TelemetrySources_t sources = {0};
  AXEBMS_Data bms_data = {0};
  ChassisWheelFeedback_t wheels[4] = {0};
  FlipskyCanFeedback_t blade_feedback = {0};
  uint32_t bms_last_good_tick = 0U;
  bool bms_sample_valid = false;
  uint8_t i;
#if SENS_IBUS_HIL_DIAG_USART1_TX_ENABLED
  SensIbusTelemetrySourceDiag_t source_diag = {0};
  TelemetrySnapshot_t telemetry_snapshot;
#endif
  (void)Flipsky_CAN_ReadFeedback(&blade_feedback);

  if (AXEBMS_RS485_ReadTelemetry(&my_bms, &bms_data,
                                 &bms_last_good_tick, &bms_sample_valid))
  {
    sources.bms.valid = bms_sample_valid && g_app.battery.data_fresh;
    sources.bms.last_good_ms = bms_last_good_tick;
    sources.bms.voltage_centivolts = bms_data.Voltage;
    sources.bms.current_deciamps = bms_data.CurCadc;
    sources.bms.soc_percent = bms_data.RSOC;
    sources.bms.min_cell_mv = bms_data.Vmin;
  }

  sources.battery_reasons = g_app.battery.reasons;
  if (g_app.battery.low_latched) sources.battery_status |= MOWER_BATTERY_WARNING;
  if (g_app.battery.low_latched || (g_app.battery.data_fresh && !g_app.battery.startup_checked))
    sources.battery_status |= MOWER_BATTERY_BLADE_INHIBIT;
  if (g_app.battery.stop_latched) sources.battery_status |= MOWER_BATTERY_STOP;

  if (chassis_control_read_wheel_feedback(wheels))
  {
    for (i = 0U; i < 4U; i++)
    {
      sources.wheels[i].valid = wheels[i].valid != 0U;
      sources.wheels[i].last_good_ms = wheels[i].last_good_tick;
      sources.wheels[i].speed_mm_per_s = wheels[i].speed_mm_per_s;
    }
  }

  sources.blade.feedback_enabled =
      FLIPSKY_REALTIME_FEEDBACK_VALIDATED != 0U;
  sources.blade.valid = blade_feedback.erpm_valid != 0U;
  sources.blade.crc_error = blade_feedback.crc_error_active != 0U;
  sources.blade.last_good_ms = blade_feedback.erpm_last_rx_tick;
  sources.blade.freshness_ms = FLIPSKY_CAN_RX_TIMEOUT_MS;
  sources.blade.actual_erpm = blade_feedback.erpm;
  sources.manual_remote_available = command_available &&
                                    command->connected &&
                                    command->link_fresh &&
                                    command->stable_online;
  sources.final_manual_run_permitted =
      SafetyOwnershipGate_IsOwnerPermitted(EXECUTION_OWNER_MANUAL_REMOTE);
#if MOWER_CH8_CONTROL_ENABLED
  sources.control_mode_valid = true;
  sources.control_mode = g_control_source.display;
  sources.final_owner_run_permitted = sources.final_manual_run_permitted ||
      SafetyOwnershipGate_IsOwnerPermitted(EXECUTION_OWNER_API);
#endif
  sources.system_locked = g_app.lock != 0U || safety->physical_latched ||
      command->remote_recoverable_latched;
  sources.emergency_active = safety->emergency_active ||
      g_app.emergency_reason_latched != 0U;
  sources.collision_active_or_latched = safety->collision_active ||
      g_app.collision_reason_latched != 0U ||
      (g_app.g_system_report_state == REPORT_FAULT_COLLISION);
  sources.tilt_active_or_latched = safety->tilt_active ||
      (g_app.g_system_report_state == REPORT_FAULT_TILT);
  sources.ibus_timeout_latched = RemoteCommand_TimeoutStopActive(command);
  sources.remote_stop_latched = command->remote_recoverable_latched &&
      (command->recoverable_latch_reason == REMOTE_LATCH_REASON_REMOTE_STOP);
  sources.ownership_transition_latched =
#if !MOWER_CH8_CONTROL_ENABLED
      (api_lockout != 0U) ||
#endif
      /* Normal CH8/stick takeover is mode 4, not an authorization fault. */
      (command->remote_recoverable_latched &&
       (command->recoverable_latch_reason == REMOTE_LATCH_REASON_OWNERSHIP_TRANSITION));
  /* Sample PD10 in every mode, independent of actuator permission. */
  sources.bag_connected = HAL_GPIO_ReadPin(GPIOD, GPIO_PIN_10) == GPIO_PIN_RESET;
  sources.bag_connection_valid = true;
#if MOWER_BLADE_OK_ENABLED
  float ultrasonic_distances[SR04_SENSOR_COUNT];
  sources.ultrasonic_enabled = g_app.cfg_ultrasonic_en != 0U;
  sources.ultrasonic_obstacle = sources.ultrasonic_enabled &&
      SR04_ReadDistances(ultrasonic_distances) &&
      (ultrasonic_distances[1] < MOWER_ULTRASONIC_NEAR_CM ||
       ultrasonic_distances[2] < MOWER_ULTRASONIC_NEAR_CM);
#endif
  sources.bag_full_valid = g_app.is_bag_full_valid && g_app.is_bag_connected;
  sources.bag_full = g_app.is_bag_full != 0U;
  sources.height_feedback = Lifter_GetHeightFeedback();
#if MOWER_BLADE_OK_ENABLED
  sources.authorization = g_exp3_hil.authority;
  sources.blade_output_bits = g_app.battery.blade_inhibited ? 0U :
      (uint8_t)(g_blade_ok_runtime_word & 7U);
#endif
  /* CANRx can preempt after the caller saved now_ms. Evaluate copied samples
   * against a clock obtained AFTER every producer snapshot has been read. */
  now_ms = HAL_GetTick();
#if MOTOR_DRIVER_USED == DRIVER_TYPE_OID
  sources.transport.query_failures = g_oid_speed_query_failures + g_can_speed_query_expired;
#endif
  sources.transport.mailbox_failures = g_can_tx_mailbox_failures;
  sources.transport.rx_overflows = g_can_rx_queue_full;
  sources.transport.bus_error_code = g_can_error_code;
  TelemetrySnapshot_Update(&sources, now_ms);
#if SENS_IBUS_HIL_DIAG_USART1_TX_ENABLED
  if (TelemetrySnapshot_Read(&telemetry_snapshot))
  {
    source_diag.bms_voltage_centivolts = bms_data.Voltage;
    source_diag.bms_current_deciamps = bms_data.CurCadc;
    source_diag.bms_soc_percent = bms_data.RSOC;
    for (i = 0U; i < 4U; i++)
    {
      source_diag.wheel_mm_per_s[i] = wheels[i].speed_mm_per_s;
    }
    source_diag.ground_speed_cm_per_s =
        telemetry_snapshot.values[TELEMETRY_VALUE_GROUND_SPEED];
    source_diag.blade_rpm =
        telemetry_snapshot.values[TELEMETRY_VALUE_BLADE_RPM];
    source_diag.work_mode =
        telemetry_snapshot.values[TELEMETRY_VALUE_WORK_MODE];
    source_diag.run_permission =
        telemetry_snapshot.values[TELEMETRY_VALUE_RUN_PERMISSION];
    source_diag.fault_bitmap =
        telemetry_snapshot.values[TELEMETRY_VALUE_DETAILED_FAULT];
    SensIbusUsart2_PublishTelemetrySourceDiag(&source_diag);
  }
#endif
}

static void EnforceSafetyOwnershipStop(void)
{
  bool stop_requested = SafetyOwnershipGate_TakeStopRequest();
#if MOWER_CH8_CONTROL_ENABLED
  stop_requested = stop_requested || g_control_source.stop;
#endif
  if (!stop_requested)
  {
    return;
  }

  g_app.Joystick[0] = 2048U;
  g_app.Joystick[1] = 2048U;
  g_app.Joystick[2] = 2048U;
  g_app.Joystick[3] = 2048U;
  g_app.knob_blade = 0U;
  g_app.receiver_status[STATUS_INDEX_BLADE_SPEED] = 0U;
  g_app.current_ramped_speed = 0.0f;
  g_app.speed = 0.0f;
  chassis_control_clear_cached_intents();
#if MOWER_CH8_CONTROL_ENABLED
  Lifter_SetHeightPermission(false);
  Lifter_SetGrassBagPermission(false);
  g_app.trigger_blade_init = 0U;
#endif
  chassis_stop();
  BladeMotor_SetSpeed(0.0f);
  Cruise_Stop();
#if REMOTE_BACKEND_FLYSKY_IBUS
  BladeManualControl_Reset(&g_blade_manual_control);
#endif
}

// 辅助函数：应用初始化
void App_Init(void)
{
  Serial_Printf(SERIAL_PORT_2, "[INIT] Application initialization...\r\n");
  TelemetrySnapshot_Reset();
  SafetyOwnershipGate_Reset();
#if MOWER_CH8_CONTROL_ENABLED
  ControlSource_Reset(&g_control_source);
  Ctrl_Mode = CONTROL_MODE_REMOTE;
  api_lockout = 0U;
#endif
  BatteryMonitor_Init(&g_app.battery);
  g_app.battery_seen_locked = true;

  // 3. 启动BMS处理逻辑
  AXEBMS_RS485_Start(&my_bms);

  // 设置刀盘电机初始速度为0
  BladeMotor_SetSpeed(0.0f);
#if REMOTE_BACKEND_FLYSKY_IBUS
  BladeManualControl_Reset(&g_blade_manual_control);
#endif
}

// 辅助函数：模块初始化
void Modules_Init(void)
{
  Serial_Printf(SERIAL_PORT_2, "[INIT] Modules initialization...\r\n");

  // 1. 电机初始化
  BladeMotor_Start();
#if REMOTE_BACKEND_FLYSKY_IBUS
  BladeManualControl_Init(&g_blade_manual_control, NULL);
#endif

  // Remote backend owns its selected transport initialization.

  // 4. Startup-only IMU init/calibration. Failure does not grant/revoke authority.
  RGB_LED_SetColor(LED_1, RGB_COLOR_YELLOW);
  AppImu_Init(&g_app.imu, &g_app.accval, &g_app.gyroval);
  g_app.last_imu_tick = g_app.imu.last_valid_ms;
  if (g_app.imu.pose_available)
    g_app.is_on_slope = (fabsf(imu_data.roll) > 4.0f || fabsf(imu_data.pitch) > 4.0f);
  RGB_LED_SetColor(LED_1, RGB_COLOR_RED);

  // 5. 其他模块

  Lifter_Init();
  AXEBMS_RS485_Init(&my_bms, 0x01);
  RGB_LED_Init();
  RGB_LED_SetColor(LED_1, RGB_COLOR_RED);
  RGB_LED_SetColor(LED_2, RGB_COLOR_RED);
  Cruise_Init();
}

// 辅助函数：解锁逻辑封装
void Check_Unlock_Sequence()
{
// 1. 定义阈值参数
// 触发阈值：摇杆推到极限 (接近0)
#define JOYSTICK_TRIGGER_LIMIT 3000
// 回中阈值：摇杆回到中间范围 (12位ADC中间是2048，设置一个宽泛的中间带)
#define JOYSTICK_CENTER_MIN 1500
#define JOYSTICK_CENTER_MAX 2600

  // 2. 获取当前按键和摇杆状态
  bool key1_pressed = g_app.key[KEY_INDEX_UNLOCK_A];
  bool key2_pressed = g_app.key[KEY_INDEX_UNLOCK_B];

  // 判断摇杆是否推到了极限位置 (大于3800)
  bool ly_at_limit = g_app.Joystick[JOYSTICK_INDEX_THROTTLE] > JOYSTICK_TRIGGER_LIMIT;
  bool ry_at_limit = g_app.Joystick[JOYSTICK_INDEX_RIGHT_Y] > JOYSTICK_TRIGGER_LIMIT;
  // Serial_Printf(SERIAL_PORT_2, "%d,%d,%d,%d\r\n", Joystick[JOYSTICK_INDEX_THROTTLE], Joystick[JOYSTICK_INDEX_RIGHT_Y],key1_pressed, key2_pressed);

  // 3. 判断是否满足【第一阶段】：双键按下 + 双摇杆推到底
  if (key1_pressed && key2_pressed && ly_at_limit && ry_at_limit)
  {
    // 如果第一阶段尚未完成，现在标记为完成
    if (!g_app.unlock_stage1_complete)
    {
      g_app.unlock_stage1_complete = true;
      // Serial_Printf(SERIAL_PORT_2, "[UNLOCK] Stage 1 OK. Please release joysticks to center.\r\n");

      // 亮黄灯提示 (等待回中)
      // RGB_LED_SetColor(LED_1, RGB_COLOR_YELLOW);
      // RGB_LED_SetColor(LED_2, RGB_COLOR_YELLOW);
    }
  }
  // 4. 判断是否满足【第二阶段】：已完成第一阶段 + 摇杆回到中间
  else if (g_app.unlock_stage1_complete)
  {
    // 获取当前摇杆数值
    uint16_t current_ly = g_app.Joystick[JOYSTICK_INDEX_THROTTLE];
    uint16_t current_ry = g_app.Joystick[JOYSTICK_INDEX_RIGHT_Y];
    // 检查摇杆是否真的回到了中间区域 (防止在边缘抖动就触发解锁)
    bool ly_centered = (current_ly > JOYSTICK_CENTER_MIN) && (current_ly < JOYSTICK_CENTER_MAX);
    bool ry_centered = (current_ry > JOYSTICK_CENTER_MIN) && (current_ry < JOYSTICK_CENTER_MAX);

    if (ly_centered && ry_centered)
    {
      if (g_app.physical_safety_latched == 0U)
      {
        g_app.g_collision_latched = 0;
        g_app.g_system_report_state = REPORT_NONE;
        RGB_LED_SetColor(LED_1, RGB_COLOR_GREEN);
        RGB_LED_SetColor(LED_2, RGB_COLOR_GREEN);
      }
      g_app.unlock_stage1_complete = false;
    }
  }
}
