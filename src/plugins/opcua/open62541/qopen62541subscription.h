// Copyright (C) 2017 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
// Qt-Security score:significant reason:default

#ifndef QOPEN62541SUBSCRIPTION_H
#define QOPEN62541SUBSCRIPTION_H

#ifdef USE_SYSTEM_OPEN62541
#include <open62541/client_subscriptions.h>
#else
#include "qopen62541.h"
#endif

#include <QtOpcUa/qopcuaeventfilterresult.h>
#include <QtOpcUa/qopcuanode.h>

#include <functional>

QT_BEGIN_NAMESPACE

class Open62541AsyncBackend;

class QOpen62541Subscription : public QObject
{
    Q_OBJECT

public:
    QOpen62541Subscription(Open62541AsyncBackend *backend, const QOpcUaMonitoringParameters &settings);
    ~QOpen62541Subscription();

    // Every service call is asynchronous: the answer comes from
    // UA_Client_run_iterate() through Open62541AsyncBackend::handleSubscriptionResponse(),
    // which finds the subscription by key(). A subscription deleted meanwhile is
    // not found, so open62541 never holds a pointer to this object.
    bool createOnServer();
    bool handleCreated(const UA_CreateSubscriptionResponse *response);
    void removeOnServer();
    void removeLocally(QOpcUa::UaStatusCode statusCode);
    void modifyMonitoring(quint64 handle, QOpcUa::NodeAttribute attr, QOpcUaMonitoringParameters::Parameter item, QVariant value);
    bool addAttributeMonitoredItem(quint64 handle, QOpcUa::NodeAttribute attr, const UA_NodeId &id, QOpcUaMonitoringParameters settings);
    bool removeAttributeMonitoredItem(quint64 handle, QOpcUa::NodeAttribute attr);
    void monitoredValueUpdated(UA_UInt32 monId, UA_DataValue *value);
    void eventReceived(UA_UInt32 monId, QVariantList list);
    void sendTimeoutNotification();

    struct MonitoredItem {
        quint64 key = 0;
        quint64 handle = 0;
        QOpcUa::NodeAttribute attr = QOpcUa::NodeAttribute::None;
        UA_UInt32 monitoredItemId = 0;
        UA_UInt32 clientHandle = 0;
        QOpcUaMonitoringParameters parameters;
        // Until the server has answered the CreateMonitoredItems request.
        bool created = false;
        bool isEvent = false;
        UA_MonitoredItemCreateRequest createRequest {};
        QOpcUaMonitoringParameters requestedParameters;
        // disableMonitoring() before the item was created.
        bool removeRequested = false;
        // modifyMonitoring() before the item was created.
        QList<std::pair<QOpcUaMonitoringParameters::Parameter, QVariant>> deferredModifications;
    };

    // What the server answered for a new monitored item, kept while the
    // SetTriggering request for it is open.
    struct CreateResult {
        UA_UInt32 monitoredItemId = 0;
        double revisedSamplingInterval = 0;
        UA_UInt32 revisedQueueSize = 0;
        bool hasFilterResult = false;
        QOpcUaEventFilterResult filterResult;
    };

    quint64 key() const;
    bool isActive() const;
    double interval() const;
    UA_UInt32 subscriptionId() const;
    int monitoredItemsCount() const;
    QOpcUaMonitoringParameters::SubscriptionType shared() const;

signals:
    void timeout(quint32 subscriptionId);

private:
    MonitoredItem *getItemForAttribute(quint64 nodeHandle, QOpcUa::NodeAttribute attr);
    void sendCreateMonitoredItem(MonitoredItem *item);
    void handleMonitoredItemCreated(quint64 itemKey, const UA_CreateMonitoredItemsResponse *response);
    void handleTriggeringOfNewItem(quint64 itemKey, const UA_SetTriggeringResponse *response,
                                   const QList<quint32> &triggeredItems, const CreateResult &createResult);
    void completeMonitoredItemCreation(MonitoredItem *item, const CreateResult &createResult,
                                       const QSet<quint32> &successfulTriggerLinks,
                                       const QHash<quint32, QOpcUa::UaStatusCode> &failedTriggerLinks);
    void failMonitoredItemCreation(MonitoredItem *item, const QOpcUaMonitoringParameters &result);
    void deleteMonitoredItemOnServer(MonitoredItem *item);
    void sendDeleteMonitoredItems(UA_UInt32 monitoredItemId, bool asOperation, std::function<void(UA_StatusCode)> handler);
    void enqueueDeletion(MonitoredItem *item);
    void enqueueModification(MonitoredItem *monItem, QOpcUaMonitoringParameters::Parameter item, const QVariant &value);

    // Modifications and deletions of monitored items run one after the
    // other, each built when the one before has its answer, as when every
    // call waited: a request built from the subscription's values must see
    // what the one before changed. cancelled is Good to run the operation, or
    // the status code to answer it with instead.
    using Operation = std::function<void(QOpcUa::UaStatusCode cancelled)>;
    void enqueueOperation(Operation operation);
    void runOperations();
    void addOperationRequest(UA_UInt32 requestId, std::function<void(QOpen62541Subscription *, void *)> handler);
    void operationFinished();
    void cancelOperations(QOpcUa::UaStatusCode statusCode);
    void forgetItem(MonitoredItem *item);
    void modifyItem(MonitoredItem *monItem, QOpcUaMonitoringParameters::Parameter item, const QVariant &value);
    UA_ExtensionObject createFilter(const QVariant &filterData);
    void createDataChangeFilter(const QOpcUaMonitoringParameters::DataChangeFilter &filter, UA_ExtensionObject *out);
    bool modifySubscriptionParameters(MonitoredItem *monItem, const QOpcUaMonitoringParameters::Parameter &item, const QVariant &value);
    void subscriptionModified(QOpcUaMonitoringParameters::Parameter item, const QVariant &value,
                              const UA_ModifySubscriptionResponse *res);
    bool modifyMonitoredItemParameters(MonitoredItem *monItem, const QOpcUaMonitoringParameters::Parameter &item, const QVariant &value);
    static QOpcUaEventFilterResult convertEventFilterResult(const UA_ExtensionObject *obj);

    Open62541AsyncBackend *m_backend;
    quint64 m_key;
    bool m_active;
    double m_interval;
    UA_UInt32 m_subscriptionId;
    UA_UInt32 m_lifetimeCount;
    UA_UInt32 m_maxKeepaliveCount;
    QOpcUaMonitoringParameters::SubscriptionType m_shared;
    quint8 m_priority;
    quint32 m_maxNotificationsPerPublish;

    QHash<quint64, MonitoredItem *> m_items; // Key -> Item; owns every item, created or not
    QHash<quint64, QHash<QOpcUa::NodeAttribute, MonitoredItem *>> m_nodeHandleToItemMapping; // Handle -> Attribute -> MonitoredItem
    QHash<UA_UInt32, MonitoredItem *> m_itemIdToItemMapping; // ItemId -> Item for fast lookup on data change; created items only
    quint64 m_nextItemKey;
    QList<Operation> m_operations;
    bool m_operationRunning = false;
    bool m_operationRequestSent = false;
    quint32 m_clientHandle;
    bool m_timeout;
};

QT_END_NAMESPACE

#endif // QOPEN62541SUBSCRIPTION_H
