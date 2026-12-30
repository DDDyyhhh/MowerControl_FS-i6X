/**
 ******************************************************************************
 * @file           : app_SerialTX.c
 * @brief          : A28/E34 USART3 and CAN transmit tasks
 ******************************************************************************
 */

#include "app_context.h"
#include "FreeRTOS.h"
#include "task.h"
#include "main.h"
#include "cmsis_os.h"
#include "serial_port.h"
#include "remote_backend_config.h"
#include "chassis_control.h"
#include "odrive_can.h"

#if REMOTE_BACKEND_A28_E34
extern osMessageQueueId_t Queue_TxDataWirelessHandle;
extern osSemaphoreId_t Sem_TxCompleteWirelessHandle;

void StartTask_WirelessTx(void *argument)
{
  UartTxMsg_t msg;

  for (;;)
  {
    if (osMessageQueueGet(Queue_TxDataWirelessHandle, &msg, NULL, osWaitForever) == osOK)
    {
      if (msg.port_id != SERIAL_PORT_3)
      {
        continue;
      }

      if (HAL_UART_Transmit_DMA(&huart3, msg.buffer, msg.len) == HAL_OK)
      {
        (void)osSemaphoreAcquire(Sem_TxCompleteWirelessHandle, 100);
      }
    }
  }
}
#endif

void StartTask_CANTx(void *argument)
{
    (void)argument;
    for (;;) {
        if (!CAN_TxScheduler_Process()) {
            osDelay(1U);
        }
    }
}
