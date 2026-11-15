// Copyright (c) Microsoft. All rights reserved.
// Licensed under the MIT license. See LICENSE file in the project root for full license information.

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "iothub_module_client_ll.h"
#include "iothub_client_options.h"
#include "iothub_message.h"
#include "azure_c_shared_utility/map.h"
#include "azure_c_shared_utility/threadapi.h"
#include "azure_c_shared_utility/crt_abstractions.h"
#include "azure_c_shared_utility/platform.h"
#include "azure_c_shared_utility/shared_util_options.h"
#include "iothubtransportmqtt.h"
#include "iothub.h"
#include "parson.h"
#include "time.h"

static double temperatureThreshold = 25;

typedef struct MESSAGE_INSTANCE_TAG
{
    IOTHUB_MESSAGE_HANDLE messageHandle;
    size_t messageTrackingId;  // For tracking the messages within the user callback.
} 
MESSAGE_INSTANCE;

size_t messagesReceivedByInput1Queue = 0;

// SendConfirmationCallback is invoked when the message that was forwarded on from 'InputQueue1Callback'
// pipeline function is confirmed.
static void SendConfirmationCallback(IOTHUB_CLIENT_CONFIRMATION_RESULT result, void* userContextCallback)
{
    // The context corresponds to which message# we were at when we sent.
    MESSAGE_INSTANCE* messageInstance = (MESSAGE_INSTANCE*)userContextCallback;
    printf("Confirmation[%zu] received for message with result = %d\r\n", messageInstance->messageTrackingId, result);
    IoTHubMessage_Destroy(messageInstance->messageHandle);
    free(messageInstance);
}

// Allocates a context for callback and clones the message.
static MESSAGE_INSTANCE* CreateMessageInstance(IOTHUB_MESSAGE_HANDLE message, size_t messageTrackingId)
{
    MESSAGE_INSTANCE* messageInstance = (MESSAGE_INSTANCE*)malloc(sizeof(MESSAGE_INSTANCE));
    if (NULL == messageInstance)
    {
        printf("Failed allocating 'MESSAGE_INSTANCE' for pipelined message\r\n");
    }
    else
    {
        memset(messageInstance, 0, sizeof(*messageInstance));

        if ((messageInstance->messageHandle = IoTHubMessage_Clone(message)) == NULL)
        {
            free(messageInstance);
            messageInstance = NULL;
        }
        else
        {
            messageInstance->messageTrackingId = messageTrackingId;
            MAP_HANDLE propMap = IoTHubMessage_Properties(messageInstance->messageHandle);
            if (propMap == NULL || Map_AddOrUpdate(propMap, "MessageType", "Alert") != MAP_OK)
            {
                printf("ERROR: Failed to add MessageType property to message\r\n");
                IoTHubMessage_Destroy(messageInstance->messageHandle);
                free(messageInstance);
                messageInstance = NULL;
            }
        }
    }

    return messageInstance;
}

static char* bytearray_to_str(const unsigned char* buffer, size_t len)
{
    char* result;

    if ((buffer == NULL && len != 0) || len == SIZE_MAX)
    {
        return NULL;
    }

    result = (char*)malloc(len + 1);
    if (result != NULL)
    {
        if (len != 0)
        {
            memcpy(result, buffer, len);
        }
        result[len] = '\0';
    }

    return result;
}

static IOTHUBMESSAGE_DISPOSITION_RESULT InputQueue1Callback(IOTHUB_MESSAGE_HANDLE message, void* userContextCallback)
{
    IOTHUBMESSAGE_DISPOSITION_RESULT result = IOTHUBMESSAGE_ACCEPTED;
    IOTHUB_CLIENT_RESULT clientResult;
    IOTHUB_MODULE_CLIENT_LL_HANDLE iotHubModuleClientHandle = (IOTHUB_MODULE_CLIENT_LL_HANDLE)userContextCallback;
    unsigned const char* messageBody;
    size_t contentSize;
    size_t messageTrackingId = messagesReceivedByInput1Queue++;
    JSON_Value* rootValue;
    JSON_Object* rootObject;
    JSON_Value* temperatureValue;
    double temperature;

    if (IoTHubMessage_GetByteArray(message, &messageBody, &contentSize) != IOTHUB_MESSAGE_OK)
    {
        printf("ERROR: Failed to read message [%zu]\r\n", messageTrackingId);
        return IOTHUBMESSAGE_ABANDONED;
    }

    char* messageText = bytearray_to_str(messageBody, contentSize);
    if (messageText == NULL)
    {
        printf("ERROR: Failed to allocate message buffer for message [%zu]\r\n", messageTrackingId);
        return IOTHUBMESSAGE_ABANDONED;
    }

    printf("Received Message [%zu]\r\n Data: [%s]\r\n", messageTrackingId, messageText);

    rootValue = json_parse_string(messageText);
    rootObject = rootValue == NULL ? NULL : json_value_get_object(rootValue);
    temperatureValue = rootObject == NULL ? NULL : json_object_dotget_value(rootObject, "machine.temperature");
    if (temperatureValue == NULL || json_value_get_type(temperatureValue) != JSONNumber)
    {
        printf("Message [%zu] has no valid machine.temperature value; not forwarding it\r\n", messageTrackingId);
    }
    else if ((temperature = json_value_get_number(temperatureValue)) > temperatureThreshold)
    {
        printf("Machine temperature %f exceeds threshold %f\r\n", temperature, temperatureThreshold);

        MESSAGE_INSTANCE* messageInstance = CreateMessageInstance(message, messageTrackingId);
        if (messageInstance == NULL)
        {
            result = IOTHUBMESSAGE_ABANDONED;
        }
        else
        {
            printf("Sending message (%zu) to the next stage in pipeline\n", messageTrackingId);
            clientResult = IoTHubModuleClient_LL_SendEventToOutputAsync(iotHubModuleClientHandle, messageInstance->messageHandle, "output1", SendConfirmationCallback, (void*)messageInstance);
            if (clientResult != IOTHUB_CLIENT_OK)
            {
                IoTHubMessage_Destroy(messageInstance->messageHandle);
                free(messageInstance);
                printf("IoTHubModuleClient_LL_SendEventToOutputAsync failed on sending msg#=%zu, err=%d\n", messageTrackingId, clientResult);
                result = IOTHUBMESSAGE_ABANDONED;
            }
        }
    }

    json_value_free(rootValue);
    free(messageText);
    return result;
}

static void moduleTwinCallback(DEVICE_TWIN_UPDATE_STATE updateState, const unsigned char* payLoad, size_t size, void* userContextCallback)
{
    char* payloadText;
    JSON_Value* rootValue;
    JSON_Object* rootObject;
    JSON_Value* temperatureThresholdValue;

    (void)userContextCallback;
    printf("Module twin update received (state=%d, size=%zu)\r\n", (int)updateState, size);

    payloadText = bytearray_to_str(payLoad, size);
    if (payloadText == NULL)
    {
        printf("ERROR: Failed to allocate module twin payload buffer\r\n");
        return;
    }

    rootValue = json_parse_string(payloadText);
    rootObject = rootValue == NULL ? NULL : json_value_get_object(rootValue);
    temperatureThresholdValue = rootObject == NULL ? NULL : json_object_dotget_value(rootObject, "desired.TemperatureThreshold");
    if (temperatureThresholdValue == NULL && rootObject != NULL)
    {
        temperatureThresholdValue = json_object_get_value(rootObject, "TemperatureThreshold");
    }

    if (temperatureThresholdValue != NULL && json_value_get_type(temperatureThresholdValue) == JSONNumber)
    {
        temperatureThreshold = json_value_get_number(temperatureThresholdValue);
        printf("Temperature threshold updated to %f\r\n", temperatureThreshold);
    }
    else
    {
        printf("Module twin update does not contain a valid TemperatureThreshold\r\n");
    }

    json_value_free(rootValue);
    free(payloadText);
}

static IOTHUB_MODULE_CLIENT_LL_HANDLE InitializeConnection()
{
    IOTHUB_MODULE_CLIENT_LL_HANDLE iotHubModuleClientHandle = NULL;

    if (IoTHub_Init() != 0)
    {
        printf("Failed to initialize the platform.\r\n");
        iotHubModuleClientHandle = NULL;
    }
    else if ((iotHubModuleClientHandle = IoTHubModuleClient_LL_CreateFromEnvironment(MQTT_Protocol)) == NULL)
    {
        printf("ERROR: IoTHubModuleClient_LL_CreateFromEnvironment failed\r\n");
    }
    else
    {
        // Uncomment the following lines to enable verbose logging.
        // bool traceOn = true;
        // IoTHubModuleClient_LL_SetOption(iotHubModuleClientHandle, OPTION_LOG_TRACE, &trace);
    }

    return iotHubModuleClientHandle;
}

static void DeInitializeConnection(IOTHUB_MODULE_CLIENT_LL_HANDLE iotHubModuleClientHandle)
{
    if (iotHubModuleClientHandle != NULL)
    {
        IoTHubModuleClient_LL_Destroy(iotHubModuleClientHandle);
    }
    IoTHub_Deinit();
}

static int SetupCallbacksForModule(IOTHUB_MODULE_CLIENT_LL_HANDLE iotHubModuleClientHandle)
{
    int ret;

    if (IoTHubModuleClient_LL_SetInputMessageCallback(iotHubModuleClientHandle, "input1", InputQueue1Callback, (void*)iotHubModuleClientHandle) != IOTHUB_CLIENT_OK)
    {
        printf("ERROR: IoTHubModuleClient_LL_SetInputMessageCallback(\"input1\")..........FAILED!\r\n");
        ret = 1;
    }
    else if (IoTHubModuleClient_LL_SetModuleTwinCallback(iotHubModuleClientHandle, moduleTwinCallback, NULL) != IOTHUB_CLIENT_OK)
    {
        printf("ERROR: IoTHubModuleClient_LL_SetModuleTwinCallback(default)..........FAILED!\r\n");
        ret = 1;
    }
    else
    {
        ret = 0;
    }

    return ret;
}

void iothub_module()
{
    IOTHUB_MODULE_CLIENT_LL_HANDLE iotHubModuleClientHandle;

    srand((unsigned int)time(NULL));

    if ((iotHubModuleClientHandle = InitializeConnection()) != NULL && SetupCallbacksForModule(iotHubModuleClientHandle) == 0)
    {
        // The receiver just loops constantly waiting for messages.
        printf("Waiting for incoming messages.\r\n");
        while (true)
        {
            IoTHubModuleClient_LL_DoWork(iotHubModuleClientHandle);
            ThreadAPI_Sleep(100);
        }
    }

    DeInitializeConnection(iotHubModuleClientHandle);
}

int main(void)
{
    iothub_module();
    return 0;
}
