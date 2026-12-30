/* Only what app/mqtt.c uses of Paho, so the unit tests need no Paho. The
 * functions are in tests/test_outputs.c. */
#ifndef STUB_MQTTASYNC_H
#define STUB_MQTTASYNC_H

#define MQTTASYNC_SUCCESS           0
#define MQTTASYNC_FAILURE           (-1)
#define MQTTVERSION_3_1_1           4
#define MQTTCLIENT_PERSISTENCE_NONE 1

typedef void *MQTTAsync;
typedef int MQTTAsync_token;

typedef struct { void *payload; int payloadlen; int qos; int retained; } MQTTAsync_message;
typedef struct { int code; const char *message; } MQTTAsync_failureData;
typedef struct { MQTTAsync_token token; } MQTTAsync_responseOptions;
typedef struct { int MQTTVersion; int maxBufferedMessages; } MQTTAsync_createOptions;
typedef struct { int timeout; } MQTTAsync_disconnectOptions;
typedef struct { const char *topicName; const char *message; int retained; int qos; } MQTTAsync_willOptions;
typedef struct { int enableServerCertAuth; int verify; const char *CApath; } MQTTAsync_SSLOptions;
typedef struct {
    int keepAliveInterval;
    int cleansession;
    int automaticReconnect;
    int minRetryInterval;
    int maxRetryInterval;
    void *context;
    void (*onFailure)(void *context, MQTTAsync_failureData *response);
    const char *username;
    const char *password;
    MQTTAsync_willOptions *will;
    MQTTAsync_SSLOptions *ssl;
} MQTTAsync_connectOptions;

#define MQTTAsync_message_initializer           {0}
#define MQTTAsync_responseOptions_initializer   {0}
#define MQTTAsync_createOptions_initializer     {0}
#define MQTTAsync_disconnectOptions_initializer {0}
#define MQTTAsync_willOptions_initializer       {0}
#define MQTTAsync_connectOptions_initializer    {0}
/* As in Paho: the CA check is on by default, the host name check is not. */
#define MQTTAsync_SSLOptions_initializer        {1, 0, 0}

typedef void MQTTAsync_connectionLost(void *context, char *cause);
typedef int MQTTAsync_messageArrived(void *context, char *topic, int length, MQTTAsync_message *message);
typedef void MQTTAsync_connected(void *context, char *cause);

int MQTTAsync_createWithOptions(MQTTAsync *client, const char *uri, const char *id, int persistence,
                                void *persistence_context, MQTTAsync_createOptions *options);
int MQTTAsync_setCallbacks(MQTTAsync client, void *context, MQTTAsync_connectionLost *lost,
                           MQTTAsync_messageArrived *arrived, void *delivered);
int MQTTAsync_setConnected(MQTTAsync client, void *context, MQTTAsync_connected *connected);
int MQTTAsync_connect(MQTTAsync client, const MQTTAsync_connectOptions *options);
int MQTTAsync_disconnect(MQTTAsync client, const MQTTAsync_disconnectOptions *options);
void MQTTAsync_destroy(MQTTAsync *client);
int MQTTAsync_sendMessage(MQTTAsync client, const char *topic, const MQTTAsync_message *message,
                          MQTTAsync_responseOptions *response);
int MQTTAsync_waitForCompletion(MQTTAsync client, MQTTAsync_token token, unsigned long timeout);
void MQTTAsync_freeMessage(MQTTAsync_message **message);
void MQTTAsync_free(void *memory);

#endif
