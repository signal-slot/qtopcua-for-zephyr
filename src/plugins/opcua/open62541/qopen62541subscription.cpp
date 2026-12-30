// Copyright (C) 2017 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
// Qt-Security score:significant reason:default

#include "qopen62541backend.h"
#include "qopen62541client.h"
#include "qopen62541node.h"
#include "qopen62541subscription.h"
#include "qopen62541utils.h"
#include "qopen62541valueconverter.h"
#include "qopen62541utils.h"
#include <private/qopcuanode_p.h>

#include "qopcuacontentfilterelementresult.h"

#include <QtCore/qloggingcategory.h>

QT_BEGIN_NAMESPACE

Q_DECLARE_LOGGING_CATEGORY(QT_OPCUA_PLUGINS_OPEN62541)

// open62541 gets the backend as context of every subscription and monitored
// item, not this object: an answer or notification for a subscription that
// has been deleted meanwhile finds nothing (Open62541AsyncBackend::subscriptionForServerId()).
static void monitoredValueHandler(UA_Client *client, UA_UInt32 subId, void *subContext, UA_UInt32 monId, void *monContext, UA_DataValue *value)
{
    Q_UNUSED(client)
    Q_UNUSED(subContext)
    auto backend = static_cast<Open62541AsyncBackend *>(monContext);
    if (QOpen62541Subscription *subscription = backend->subscriptionForServerId(subId))
        subscription->monitoredValueUpdated(monId, value);
}

static void stateChangeHandler(UA_Client *client, UA_UInt32 subId, void *subContext, UA_StatusChangeNotification *notification)
{
    Q_UNUSED(client);

    if (notification->status != UA_STATUSCODE_BADTIMEOUT)
        return;

    auto backend = static_cast<Open62541AsyncBackend *>(subContext);
    if (QOpen62541Subscription *sub = backend->subscriptionForServerId(subId))
        sub->sendTimeoutNotification();
}

static void eventHandler(UA_Client *client, UA_UInt32 subId, void *subContext, UA_UInt32 monId, void *monContext,
                         UA_KeyValueMap eventFields)
{
    Q_UNUSED(client);
    Q_UNUSED(subContext);

    auto backend = static_cast<Open62541AsyncBackend *>(monContext);
    QOpen62541Subscription *subscription = backend->subscriptionForServerId(subId);
    if (!subscription)
        return;

    QVariantList list;
    for (size_t i = 0; i < eventFields.mapSize; ++i)
        list.append(QOpen62541ValueConverter::toQVariant(eventFields.map[i].value));
    subscription->eventReceived(monId, list);
}

// The answer to any request of a subscription; the backend finds the request by its id.
template <typename Response>
static void subscriptionResponseCallback(UA_Client *client, void *userdata, UA_UInt32 requestId, Response *response)
{
    Q_UNUSED(client);
    static_cast<Open62541AsyncBackend *>(userdata)->handleSubscriptionResponse(requestId, response);
}

static UA_StatusCode firstResult(UA_StatusCode serviceResult, size_t resultsSize, const UA_StatusCode *results)
{
    if (serviceResult != UA_STATUSCODE_GOOD)
        return serviceResult;
    return resultsSize ? results[0] : UA_STATUSCODE_BADUNEXPECTEDERROR;
}

static void deleteItem(QOpen62541Subscription::MonitoredItem *item)
{
    UA_MonitoredItemCreateRequest_clear(&item->createRequest);
    delete item;
}

QOpen62541Subscription::QOpen62541Subscription(Open62541AsyncBackend *backend, const QOpcUaMonitoringParameters &settings)
    : m_backend(backend)
    , m_key(0)
    , m_active(false)
    , m_interval(settings.publishingInterval())
    , m_subscriptionId(0)
    , m_lifetimeCount(settings.lifetimeCount() ? settings.lifetimeCount() : UA_CreateSubscriptionRequest_default().requestedLifetimeCount)
    , m_maxKeepaliveCount(settings.maxKeepAliveCount() ? settings.maxKeepAliveCount() : UA_CreateSubscriptionRequest_default().requestedMaxKeepAliveCount)
    , m_shared(settings.subscriptionType())
    , m_priority(settings.priority())
    , m_maxNotificationsPerPublish(settings.maxNotificationsPerPublish())
    , m_nextItemKey(0)
    , m_clientHandle(0)
    , m_timeout(false)
{
    m_key = m_backend->registerSubscription(this);
}

QOpen62541Subscription::~QOpen62541Subscription()
{
    // Requests still open find no subscription; their handlers report what
    // the application waits for.
    m_backend->unregisterSubscription(m_key);
    for (auto item : std::as_const(m_items))
        deleteItem(item);
}

bool QOpen62541Subscription::createOnServer()
{
    UA_CreateSubscriptionRequest req = UA_CreateSubscriptionRequest_default();
    req.requestedPublishingInterval = m_interval;
    req.requestedLifetimeCount = m_lifetimeCount;
    req.requestedMaxKeepAliveCount = m_maxKeepaliveCount;
    req.priority = m_priority;
    req.maxNotificationsPerPublish = m_maxNotificationsPerPublish;

    UA_UInt32 requestId = 0;
    const UA_StatusCode result = UA_Client_Subscriptions_create_async(m_backend->m_uaclient, req, m_backend, stateChangeHandler, nullptr,
                                                                      subscriptionResponseCallback<UA_CreateSubscriptionResponse>,
                                                                      m_backend, &requestId);
    if (result != UA_STATUSCODE_GOOD) {
        qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not create subscription with interval" << m_interval << UA_StatusCode_name(result);
        return false;
    }

    Open62541AsyncBackend *backend = m_backend;
    m_backend->addSubscriptionRequest(requestId, m_key, [backend](QOpen62541Subscription *sub, void *response) {
        backend->subscriptionCreated(sub, static_cast<UA_CreateSubscriptionResponse *>(response));
    });
    m_backend->triggerIterateClient();
    return true;
}

bool QOpen62541Subscription::handleCreated(const UA_CreateSubscriptionResponse *response)
{
    if (response->responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
        qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not create subscription with interval" << m_interval
                                              << UA_StatusCode_name(response->responseHeader.serviceResult);
        // As before, the items waiting for this subscription fail with BadSubscriptionIdInvalid.
        const auto items = m_items.values();
        for (auto item : items) {
            QOpcUaMonitoringParameters s;
            s.setStatusCode(QOpcUa::UaStatusCode::BadSubscriptionIdInvalid);
            failMonitoredItemCreation(item, s);
        }
        return false;
    }

    m_active = true;
    m_subscriptionId = response->subscriptionId;
    m_maxKeepaliveCount = response->revisedMaxKeepAliveCount;
    m_lifetimeCount = response->revisedLifetimeCount;
    m_interval = response->revisedPublishingInterval;

    const auto items = m_items.values();
    for (auto item : items)
        sendCreateMonitoredItem(item);
    return true;
}

void QOpen62541Subscription::removeOnServer()
{
    if (m_active && m_subscriptionId) {
        UA_DeleteSubscriptionsRequest req;
        UA_DeleteSubscriptionsRequest_init(&req);
        req.subscriptionIdsSize = 1;
        req.subscriptionIds = &m_subscriptionId;
        UA_UInt32 requestId = 0;
        const UA_StatusCode result = UA_Client_Subscriptions_delete_async(m_backend->m_uaclient, req,
                                                                          subscriptionResponseCallback<UA_DeleteSubscriptionsResponse>,
                                                                          m_backend, &requestId);
        const UA_UInt32 subscriptionId = m_subscriptionId;
        if (result == UA_STATUSCODE_GOOD) {
            m_backend->addSubscriptionRequest(requestId, m_key, [subscriptionId](QOpen62541Subscription *, void *response) {
                const auto res = static_cast<UA_DeleteSubscriptionsResponse *>(response);
                const UA_StatusCode status = firstResult(res->responseHeader.serviceResult, res->resultsSize, res->results);
                if (status != UA_STATUSCODE_GOOD)
                    qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not delete subscription" << subscriptionId << UA_StatusCode_name(status);
            });
            m_backend->triggerIterateClient();
        } else {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not delete subscription" << subscriptionId << UA_StatusCode_name(result);
        }
    }
    // A subscription still being created is deleted on the server when the
    // answer comes (Open62541AsyncBackend::subscriptionCreated()).

    removeLocally(m_timeout ? QOpcUa::UaStatusCode::BadTimeout : QOpcUa::UaStatusCode::BadDisconnect);
}

void QOpen62541Subscription::removeLocally(QOpcUa::UaStatusCode statusCode)
{
    m_active = false;
    m_subscriptionId = 0;
    cancelOperations(statusCode);

    // Monitored items not created yet get the answer to enableMonitoring(),
    // the others that to disableMonitoring(), as before.
    for (auto it : std::as_const(m_items)) {
        QOpcUaMonitoringParameters s;
        s.setStatusCode(statusCode);
        emit m_backend->monitoringEnableDisable(it->handle, it->attr, !it->created, s);
        for (const auto &modification : std::as_const(it->deferredModifications)) {
            QOpcUaMonitoringParameters p;
            p.setStatusCode(statusCode);
            emit m_backend->monitoringStatusChanged(it->handle, it->attr, modification.first, p);
        }
        if (it->removeRequested) { // only items not created yet are left with it
            QOpcUaMonitoringParameters r;
            r.setStatusCode(statusCode);
            emit m_backend->monitoringEnableDisable(it->handle, it->attr, false, r);
        }
        deleteItem(it);
    }

    m_items.clear();
    m_itemIdToItemMapping.clear();
    m_nodeHandleToItemMapping.clear();
}

bool QOpen62541Subscription::addAttributeMonitoredItem(quint64 handle, QOpcUa::NodeAttribute attr, const UA_NodeId &id, QOpcUaMonitoringParameters settings)
{
    auto item = new MonitoredItem;
    UA_MonitoredItemCreateRequest &req = item->createRequest;
    UA_MonitoredItemCreateRequest_init(&req);
    req.itemToMonitor.attributeId = QOpen62541ValueConverter::toUaAttributeId(attr);
    UA_NodeId_copy(&id, &(req.itemToMonitor.nodeId));
    if (settings.indexRange().size())
        QOpen62541ValueConverter::scalarFromQt<UA_String, QString>(settings.indexRange(), &req.itemToMonitor.indexRange);
    req.monitoringMode = static_cast<UA_MonitoringMode>(settings.monitoringMode());
    req.requestedParameters.samplingInterval = qFuzzyIsNull(settings.samplingInterval()) ? m_interval : settings.samplingInterval();
    req.requestedParameters.queueSize = settings.queueSize() == 0 ? 1 : settings.queueSize();
    req.requestedParameters.discardOldest = settings.discardOldest();
    req.requestedParameters.clientHandle = ++m_clientHandle;

    if (settings.filter().isValid()) {
        UA_ExtensionObject filter = createFilter(settings.filter());
        if (filter.content.decoded.data)
            req.requestedParameters.filter = filter;
        else {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not create monitored item, filter creation failed";
            QOpcUaMonitoringParameters s;
            s.setStatusCode(QOpcUa::UaStatusCode::BadInternalError);
            emit m_backend->monitoringEnableDisable(handle, attr, true, s);
            deleteItem(item);
            return false;
        }
    }

    item->key = ++m_nextItemKey;
    item->handle = handle;
    item->attr = attr;
    item->clientHandle = m_clientHandle;
    item->isEvent = attr == QOpcUa::NodeAttribute::EventNotifier
            && settings.filter().canConvert<QOpcUaMonitoringParameters::EventFilter>();
    item->requestedParameters = settings;
    m_items[item->key] = item;
    m_nodeHandleToItemMapping[handle][attr] = item;

    // A subscription the server has not created yet sends its items then (handleCreated()).
    if (m_active)
        sendCreateMonitoredItem(item);
    return true;
}

void QOpen62541Subscription::sendCreateMonitoredItem(MonitoredItem *item)
{
    UA_CreateMonitoredItemsRequest req;
    UA_CreateMonitoredItemsRequest_init(&req);
    req.subscriptionId = m_subscriptionId;
    req.timestampsToReturn = UA_TIMESTAMPSTORETURN_BOTH;
    req.itemsToCreateSize = 1;
    req.itemsToCreate = &item->createRequest; // encoded before the call returns

    // open62541 copies the context and the callback into its own monitored item.
    // No delete callbacks: open62541 would call a null one when it fails to create
    // the item locally.
    void *context = m_backend;
    UA_UInt32 requestId = 0;
    UA_StatusCode result;
    if (item->isEvent) {
        UA_Client_EventNotificationCallback callback = eventHandler;
        result = UA_Client_MonitoredItems_createEvents_async(m_backend->m_uaclient, req, &context, &callback, nullptr,
                                                             subscriptionResponseCallback<UA_CreateMonitoredItemsResponse>,
                                                             m_backend, &requestId);
    } else {
        UA_Client_DataChangeNotificationCallback callback = monitoredValueHandler;
        result = UA_Client_MonitoredItems_createDataChanges_async(m_backend->m_uaclient, req, &context, &callback, nullptr,
                                                                  subscriptionResponseCallback<UA_CreateMonitoredItemsResponse>,
                                                                  m_backend, &requestId);
    }

    if (result != UA_STATUSCODE_GOOD) {
        qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not add monitored item for" << item->attr << ":" << UA_StatusCode_name(result);
        QOpcUaMonitoringParameters s;
        s.setStatusCode(static_cast<QOpcUa::UaStatusCode>(result));
        failMonitoredItemCreation(item, s);
        return;
    }

    const quint64 itemKey = item->key;
    m_backend->addSubscriptionRequest(requestId, m_key, [itemKey](QOpen62541Subscription *sub, void *response) {
        // A subscription deleted meanwhile has answered enableMonitoring() already (removeLocally()).
        if (sub)
            sub->handleMonitoredItemCreated(itemKey, static_cast<UA_CreateMonitoredItemsResponse *>(response));
    });
    m_backend->triggerIterateClient();
}

void QOpen62541Subscription::handleMonitoredItemCreated(quint64 itemKey, const UA_CreateMonitoredItemsResponse *response)
{
    MonitoredItem *item = m_items.value(itemKey);
    if (!item)
        return;

    UA_StatusCode status = response->responseHeader.serviceResult;
    if (status == UA_STATUSCODE_GOOD)
        status = response->resultsSize ? response->results[0].statusCode : UA_STATUSCODE_BADUNEXPECTEDERROR;
    if (status != UA_STATUSCODE_GOOD) {
        qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not add monitored item for" << item->attr << "of node"
                                              << Open62541Utils::nodeIdToQString(item->createRequest.itemToMonitor.nodeId)
                                              << ":" << UA_StatusCode_name(status);
        QOpcUaMonitoringParameters s;
        s.setStatusCode(static_cast<QOpcUa::UaStatusCode>(status));
        failMonitoredItemCreation(item, s);
        return;
    }

    const UA_MonitoredItemCreateResult &res = response->results[0];
    CreateResult createResult;
    createResult.monitoredItemId = res.monitoredItemId;
    createResult.revisedSamplingInterval = res.revisedSamplingInterval;
    createResult.revisedQueueSize = res.revisedQueueSize;
    if (res.filterResult.encoding >= UA_EXTENSIONOBJECT_DECODED &&
            res.filterResult.content.decoded.type == &UA_TYPES[UA_TYPES_EVENTFILTERRESULT]) {
        createResult.hasFilterResult = true;
        createResult.filterResult = convertEventFilterResult(&res.filterResult);
    }

    // From here on the item is on the server: notifications find it, and
    // removing it deletes it there.
    item->created = true;
    item->monitoredItemId = res.monitoredItemId;
    m_itemIdToItemMapping[item->monitoredItemId] = item;

    if (item->requestedParameters.triggeredItemIds().isEmpty()) {
        completeMonitoredItemCreation(item, createResult, {}, {});
        return;
    }

    const QList<quint32> triggeredItems = item->requestedParameters.triggeredItemIds().values();
    UA_SetTriggeringRequest req;
    UA_SetTriggeringRequest_init(&req);
    req.subscriptionId = m_subscriptionId;
    req.triggeringItemId = item->monitoredItemId;
    req.linksToAddSize = triggeredItems.size();
    req.linksToAdd = const_cast<quint32 *>(triggeredItems.constData()); // encoded before the call returns

    UA_UInt32 requestId = 0;
    const UA_StatusCode result = UA_Client_MonitoredItems_setTriggering_async(m_backend->m_uaclient, req,
                                                                              subscriptionResponseCallback<UA_SetTriggeringResponse>,
                                                                              m_backend, &requestId);
    if (result != UA_STATUSCODE_GOOD) {
        UA_SetTriggeringResponse failed;
        UA_SetTriggeringResponse_init(&failed);
        failed.responseHeader.serviceResult = result;
        handleTriggeringOfNewItem(itemKey, &failed, triggeredItems, createResult);
        return;
    }
    m_backend->addSubscriptionRequest(requestId, m_key, [itemKey, triggeredItems, createResult](QOpen62541Subscription *sub, void *response) {
        if (sub)
            sub->handleTriggeringOfNewItem(itemKey, static_cast<UA_SetTriggeringResponse *>(response), triggeredItems, createResult);
    });
    m_backend->triggerIterateClient();
}

void QOpen62541Subscription::handleTriggeringOfNewItem(quint64 itemKey, const UA_SetTriggeringResponse *response,
                                                       const QList<quint32> &triggeredItems, const CreateResult &createResult)
{
    MonitoredItem *item = m_items.value(itemKey);
    if (!item)
        return;

    QSet<quint32> successfulTriggerLinks;
    QHash<quint32, QOpcUa::UaStatusCode> failedTriggerLinks;

    if (response->responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
        qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not set triggering item it for" << item->attr << "of node"
                                              << Open62541Utils::nodeIdToQString(item->createRequest.itemToMonitor.nodeId) << ":"
                                              << UA_StatusCode_name(response->responseHeader.serviceResult);

        for (const auto &entry : triggeredItems)
            failedTriggerLinks.insert(entry, QOpcUa::UaStatusCode(response->responseHeader.serviceResult));

        // Remove the new monitored item
        sendDeleteMonitoredItems(item->monitoredItemId, false, {});

        QOpcUaMonitoringParameters s;
        s.setStatusCode(static_cast<QOpcUa::UaStatusCode>(response->responseHeader.serviceResult));
        s.setFailedTriggeredItemsStatus(failedTriggerLinks);
        failMonitoredItemCreation(item, s);
        return;
    }

    for (size_t i = 0; i < response->addResultsSize && i < size_t(triggeredItems.size()); ++i) {
        if (response->addResults[i] == UA_STATUSCODE_GOOD) {
            successfulTriggerLinks.insert(triggeredItems.at(i));
        } else {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Failed to add trigger link" << item->monitoredItemId
                                                  << "->" << triggeredItems.at(i) << "on subscription" << m_subscriptionId
                                                  << "with status"
                                                  << UA_StatusCode_name(response->addResults[i]);
            failedTriggerLinks.insert(triggeredItems.at(i), QOpcUa::UaStatusCode(response->addResults[i]));
        }
    }

    completeMonitoredItemCreation(item, createResult, successfulTriggerLinks, failedTriggerLinks);
}

void QOpen62541Subscription::completeMonitoredItemCreation(MonitoredItem *item, const CreateResult &createResult,
                                                           const QSet<quint32> &successfulTriggerLinks,
                                                           const QHash<quint32, QOpcUa::UaStatusCode> &failedTriggerLinks)
{
    QOpcUaMonitoringParameters s = item->requestedParameters;
    s.setSubscriptionId(m_subscriptionId);
    s.setPublishingInterval(m_interval);
    s.setMaxKeepAliveCount(m_maxKeepaliveCount);
    s.setLifetimeCount(m_lifetimeCount);
    s.setStatusCode(QOpcUa::UaStatusCode::Good);
    s.setSamplingInterval(createResult.revisedSamplingInterval);
    s.setQueueSize(createResult.revisedQueueSize);
    s.setMonitoredItemId(createResult.monitoredItemId);
    s.setTriggeredItemIds(successfulTriggerLinks);
    s.setFailedTriggeredItemsStatus(failedTriggerLinks);
    item->parameters = s;
    UA_MonitoredItemCreateRequest_clear(&item->createRequest);

    if (createResult.hasFilterResult)
        s.setFilterResult(createResult.filterResult);
    else
        s.clearFilterResult();

    emit m_backend->monitoringEnableDisable(item->handle, item->attr, true, s);

    // What the application asked for meanwhile, in its order.
    const auto modifications = std::exchange(item->deferredModifications, {});
    for (const auto &modification : modifications)
        enqueueModification(item, modification.first, modification.second);
    if (item->removeRequested)
        enqueueDeletion(item);
}

void QOpen62541Subscription::failMonitoredItemCreation(MonitoredItem *item, const QOpcUaMonitoringParameters &result)
{
    emit m_backend->monitoringEnableDisable(item->handle, item->attr, true, result);

    // What the application asked for meanwhile finds no monitored item, as
    // it would have after a failed enableMonitoring() before.
    for (const auto &modification : std::as_const(item->deferredModifications)) {
        QOpcUaMonitoringParameters p;
        p.setStatusCode(QOpcUa::UaStatusCode::BadMonitoredItemIdInvalid);
        emit m_backend->monitoringStatusChanged(item->handle, item->attr, modification.first, p);
    }
    if (item->removeRequested) {
        QOpcUaMonitoringParameters s;
        s.setStatusCode(QOpcUa::UaStatusCode::BadMonitoredItemIdInvalid);
        emit m_backend->monitoringEnableDisable(item->handle, item->attr, false, s);
    } else {
        m_backend->removeAttributeMapping(item->handle, item->attr, this);
    }
    forgetItem(item);
}

void QOpen62541Subscription::forgetItem(MonitoredItem *item)
{
    m_items.remove(item->key);
    if (item->created)
        m_itemIdToItemMapping.remove(item->monitoredItemId);
    const auto it = m_nodeHandleToItemMapping.find(item->handle);
    if (it != m_nodeHandleToItemMapping.end() && it->value(item->attr) == item) {
        it->remove(item->attr);
        if (it->empty())
            m_nodeHandleToItemMapping.erase(it);
    }
    deleteItem(item);
}

bool QOpen62541Subscription::removeAttributeMonitoredItem(quint64 handle, QOpcUa::NodeAttribute attr)
{
    MonitoredItem *item = getItemForAttribute(handle, attr);
    if (!item) {
        qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "There is no monitored item for this attribute";
        QOpcUaMonitoringParameters s;
        s.setStatusCode(QOpcUa::UaStatusCode::BadMonitoredItemIdInvalid);
        emit m_backend->monitoringEnableDisable(handle, attr, false, s);
        return false;
    }

    // The attribute is free for a new monitored item at once. An item not
    // created yet is deleted once it is (completeMonitoredItemCreation()), the
    // others after the operations queued before.
    item->removeRequested = true;
    auto it = m_nodeHandleToItemMapping.find(handle);
    it->remove(attr);
    if (it->empty())
        m_nodeHandleToItemMapping.erase(it);
    if (item->created)
        enqueueDeletion(item);
    return true;
}

void QOpen62541Subscription::enqueueDeletion(MonitoredItem *item)
{
    const quint64 itemKey = item->key;
    enqueueOperation([this, itemKey](QOpcUa::UaStatusCode cancelled) {
        MonitoredItem *current = m_items.value(itemKey);
        if (!current)
            return;
        if (cancelled != QOpcUa::UaStatusCode::Good) {
            QOpcUaMonitoringParameters s;
            s.setStatusCode(cancelled);
            emit m_backend->monitoringEnableDisable(current->handle, current->attr, false, s);
            forgetItem(current);
            return;
        }
        deleteMonitoredItemOnServer(current);
    });
}

void QOpen62541Subscription::deleteMonitoredItemOnServer(MonitoredItem *item)
{
    const quint64 handle = item->handle;
    const QOpcUa::NodeAttribute attr = item->attr;
    const UA_UInt32 monitoredItemId = item->monitoredItemId;
    const UA_UInt32 subscriptionId = m_subscriptionId;
    Open62541AsyncBackend *backend = m_backend;
    // Gone at once, as before: no more notifications for it.
    forgetItem(item);

    sendDeleteMonitoredItems(monitoredItemId, true, [=](UA_StatusCode status) {
        if (status != UA_STATUSCODE_GOOD)
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not remove monitored item" << monitoredItemId << "from subscription" << subscriptionId << ":" << UA_StatusCode_name(status);
        QOpcUaMonitoringParameters s;
        s.setStatusCode(static_cast<QOpcUa::UaStatusCode>(status));
        emit backend->monitoringEnableDisable(handle, attr, false, s);
    });
}

void QOpen62541Subscription::sendDeleteMonitoredItems(UA_UInt32 monitoredItemId, bool asOperation,
                                                      std::function<void(UA_StatusCode)> handler)
{
    UA_DeleteMonitoredItemsRequest req;
    UA_DeleteMonitoredItemsRequest_init(&req);
    req.subscriptionId = m_subscriptionId;
    req.monitoredItemIdsSize = 1;
    req.monitoredItemIds = &monitoredItemId;

    UA_UInt32 requestId = 0;
    const UA_StatusCode result = UA_Client_MonitoredItems_delete_async(m_backend->m_uaclient, req,
                                                                       subscriptionResponseCallback<UA_DeleteMonitoredItemsResponse>,
                                                                       m_backend, &requestId);
    if (result != UA_STATUSCODE_GOOD) {
        if (handler)
            handler(result);
        return;
    }
    // The handler runs also when the subscription has been deleted meanwhile:
    // the application waits for the answer to disableMonitoring().
    auto responseHandler = [handler](QOpen62541Subscription *, void *response) {
        const auto res = static_cast<UA_DeleteMonitoredItemsResponse *>(response);
        if (handler)
            handler(firstResult(res->responseHeader.serviceResult, res->resultsSize, res->results));
    };
    if (asOperation)
        addOperationRequest(requestId, responseHandler);
    else
        m_backend->addSubscriptionRequest(requestId, m_key, responseHandler);
    m_backend->triggerIterateClient();
}

void QOpen62541Subscription::modifyMonitoring(quint64 handle, QOpcUa::NodeAttribute attr, QOpcUaMonitoringParameters::Parameter item, QVariant value)
{
    MonitoredItem *monItem = getItemForAttribute(handle, attr);
    if (!monItem) {
        qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not modify parameter" << item << "there are no monitored items";
        QOpcUaMonitoringParameters p;
        p.setStatusCode(QOpcUa::UaStatusCode::BadAttributeIdInvalid);
        emit m_backend->monitoringStatusChanged(handle, attr, item, p);
        return;
    }

    // Done once the server has created the item (completeMonitoredItemCreation()).
    if (!monItem->created) {
        monItem->deferredModifications.append({item, value});
        return;
    }

    enqueueModification(monItem, item, value);
}

void QOpen62541Subscription::enqueueModification(MonitoredItem *monItem, QOpcUaMonitoringParameters::Parameter item, const QVariant &value)
{
    const quint64 itemKey = monItem->key;
    const quint64 handle = monItem->handle;
    const QOpcUa::NodeAttribute attr = monItem->attr;
    enqueueOperation([this, itemKey, handle, attr, item, value](QOpcUa::UaStatusCode cancelled) {
        MonitoredItem *current = m_items.value(itemKey);
        if (cancelled != QOpcUa::UaStatusCode::Good || !current) {
            QOpcUaMonitoringParameters p;
            p.setStatusCode(cancelled != QOpcUa::UaStatusCode::Good ? cancelled : QOpcUa::UaStatusCode::BadMonitoredItemIdInvalid);
            emit m_backend->monitoringStatusChanged(handle, attr, item, p);
            return;
        }
        modifyItem(current, item, value);
    });
}

void QOpen62541Subscription::enqueueOperation(Operation operation)
{
    m_operations.append(std::move(operation));
    runOperations();
}

void QOpen62541Subscription::runOperations()
{
    while (!m_operationRunning && !m_operations.isEmpty()) {
        const Operation operation = m_operations.takeFirst();
        // A signal emitted by the operation may queue another one meanwhile.
        m_operationRunning = true;
        m_operationRequestSent = false;
        operation(QOpcUa::UaStatusCode::Good);
        m_operationRunning = m_operationRequestSent;
    }
}

void QOpen62541Subscription::addOperationRequest(UA_UInt32 requestId, std::function<void(QOpen62541Subscription *, void *)> handler)
{
    m_operationRequestSent = true;
    m_backend->addSubscriptionRequest(requestId, m_key, [handler](QOpen62541Subscription *sub, void *response) {
        handler(sub, response);
        if (sub)
            sub->operationFinished();
    });
}

void QOpen62541Subscription::operationFinished()
{
    m_operationRunning = false;
    runOperations();
}

void QOpen62541Subscription::cancelOperations(QOpcUa::UaStatusCode statusCode)
{
    // The answer of an operation sent already finds no subscription.
    m_operationRunning = false;
    const auto operations = std::exchange(m_operations, {});
    for (const auto &operation : operations)
        operation(statusCode);
}

void QOpen62541Subscription::modifyItem(MonitoredItem *monItem, QOpcUaMonitoringParameters::Parameter item, const QVariant &value)
{
    const quint64 handle = monItem->handle;
    const QOpcUa::NodeAttribute attr = monItem->attr;
    const quint64 itemKey = monItem->key;
    Open62541AsyncBackend *backend = m_backend;
    QOpcUaMonitoringParameters p = monItem->parameters;
    p.setStatusCode(QOpcUa::UaStatusCode::BadNotImplemented);

    // SetPublishingMode service
    if (item == QOpcUaMonitoringParameters::Parameter::PublishingEnabled) {
        if (value.metaType().id() != QMetaType::Bool) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "New value for PublishingEnabled is not a boolean";
            p.setStatusCode(QOpcUa::UaStatusCode::BadTypeMismatch);
            emit m_backend->monitoringStatusChanged(handle, attr, item, p);
            return;
        }

        UA_SetPublishingModeRequest req;
        UA_SetPublishingModeRequest_init(&req);
        req.publishingEnabled = value.toBool();
        req.subscriptionIdsSize = 1;
        req.subscriptionIds = &m_subscriptionId;
        UA_UInt32 requestId = 0;
        // open62541 has no helper for SetPublishingMode without waiting.
        const UA_StatusCode result = __UA_Client_AsyncService(m_backend->m_uaclient, &req, &UA_TYPES[UA_TYPES_SETPUBLISHINGMODEREQUEST],
                                                              subscriptionResponseCallback<void>,
                                                              &UA_TYPES[UA_TYPES_SETPUBLISHINGMODERESPONSE], m_backend, &requestId);
        const bool enabled = value.toBool();
        auto handler = [=](UA_StatusCode serviceResult, size_t resultsSize, const UA_StatusCode *results) mutable {
            if (serviceResult != UA_STATUSCODE_GOOD) {
                qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Failed to set publishing mode:" << serviceResult;
                p.setStatusCode(static_cast<QOpcUa::UaStatusCode>(serviceResult));
                emit backend->monitoringStatusChanged(handle, attr, item, p);
                return;
            }
            const UA_StatusCode status = firstResult(serviceResult, resultsSize, results);
            if (status == UA_STATUSCODE_GOOD)
                p.setPublishingEnabled(enabled);
            p.setStatusCode(static_cast<QOpcUa::UaStatusCode>(status));
            emit backend->monitoringStatusChanged(handle, attr, item, p);
        };
        if (result != UA_STATUSCODE_GOOD) {
            handler(result, 0, nullptr);
            return;
        }
        addOperationRequest(requestId, [handler](QOpen62541Subscription *, void *response) mutable {
            const auto res = static_cast<UA_SetPublishingModeResponse *>(response);
            handler(res->responseHeader.serviceResult, res->resultsSize, res->results);
        });
        m_backend->triggerIterateClient();
        return;
    }

    // SetMonitoringMode service
    if (item == QOpcUaMonitoringParameters::Parameter::MonitoringMode) {
        if (value.userType() != QMetaType::fromType<QOpcUaMonitoringParameters::MonitoringMode>().id()) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "New value for MonitoringMode is not a monitoring mode";
            p.setStatusCode(QOpcUa::UaStatusCode::BadTypeMismatch);
            emit m_backend->monitoringStatusChanged(handle, attr, item, p);
            return;
        }

        UA_SetMonitoringModeRequest req;
        UA_SetMonitoringModeRequest_init(&req);
        req.monitoringMode = static_cast<UA_MonitoringMode>(value.value<QOpcUaMonitoringParameters::MonitoringMode>());
        req.monitoredItemIdsSize = 1;
        req.monitoredItemIds = &monItem->monitoredItemId;
        req.subscriptionId = m_subscriptionId;
        UA_UInt32 requestId = 0;
        const UA_StatusCode result = UA_Client_MonitoredItems_setMonitoringMode_async(m_backend->m_uaclient, req,
                                                                                      subscriptionResponseCallback<UA_SetMonitoringModeResponse>,
                                                                                      m_backend, &requestId);
        const auto mode = value.value<QOpcUaMonitoringParameters::MonitoringMode>();
        auto handler = [=](UA_StatusCode serviceResult, size_t resultsSize, const UA_StatusCode *results) mutable {
            if (serviceResult != UA_STATUSCODE_GOOD) {
                qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Failed to set monitoring mode:" << serviceResult;
                p.setStatusCode(static_cast<QOpcUa::UaStatusCode>(serviceResult));
                emit backend->monitoringStatusChanged(handle, attr, item, p);
                return;
            }
            const UA_StatusCode status = firstResult(serviceResult, resultsSize, results);
            if (status == UA_STATUSCODE_GOOD)
                p.setMonitoringMode(mode);
            p.setStatusCode(static_cast<QOpcUa::UaStatusCode>(status));
            emit backend->monitoringStatusChanged(handle, attr, item, p);
        };
        if (result != UA_STATUSCODE_GOOD) {
            handler(result, 0, nullptr);
            return;
        }
        addOperationRequest(requestId, [handler](QOpen62541Subscription *, void *response) mutable {
            const auto res = static_cast<UA_SetMonitoringModeResponse *>(response);
            handler(res->responseHeader.serviceResult, res->resultsSize, res->results);
        });
        m_backend->triggerIterateClient();
        return;
    }

    // SetTriggering service
    if (item == QOpcUaMonitoringParameters::Parameter::TriggeredItemIds) {
        if (!value.canConvert<QSet<quint32>>()) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not modify triggering item id, value is not a set of quint32";
            p.setStatusCode(QOpcUa::UaStatusCode::BadTypeMismatch);
            emit m_backend->monitoringStatusChanged(handle, attr, item, p);
            return;
        }

        const auto triggeredItemIds = value.value<QSet<quint32>>();

        UA_SetTriggeringRequest triggeringReq;
        UA_SetTriggeringRequest_init(&triggeringReq);
        triggeringReq.subscriptionId = m_subscriptionId;
        triggeringReq.triggeringItemId = monItem->monitoredItemId;

        QList<quint32> itemsToRemove;
        QList<quint32> itemsToAdd;

        if (triggeredItemIds.isEmpty() && !monItem->parameters.triggeredItemIds().isEmpty()) {
            itemsToRemove = monItem->parameters.triggeredItemIds().values();
        } else if (!triggeredItemIds.isEmpty()) {
            itemsToAdd = triggeredItemIds.values();
            itemsToRemove = monItem->parameters.triggeredItemIds().subtract(triggeredItemIds).values();
        }

        if (itemsToAdd.isEmpty() && itemsToRemove.isEmpty()) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Nothing to do for TriggeredItemIds";
            p.setStatusCode(QOpcUa::UaStatusCode::Good);
            emit m_backend->monitoringStatusChanged(handle, attr, item, p);
            return;
        }

        if (!itemsToAdd.isEmpty()) {
            triggeringReq.linksToAddSize = itemsToAdd.size();
            triggeringReq.linksToAdd = itemsToAdd.data();
        }

        if (!itemsToRemove.isEmpty()) {
            triggeringReq.linksToRemoveSize = itemsToRemove.size();
            triggeringReq.linksToRemove = itemsToRemove.data();
        }

        UA_UInt32 requestId = 0;
        const UA_StatusCode result = UA_Client_MonitoredItems_setTriggering_async(m_backend->m_uaclient, triggeringReq,
                                                                                  subscriptionResponseCallback<UA_SetTriggeringResponse>,
                                                                                  m_backend, &requestId);
        const UA_UInt32 triggeringItemId = monItem->monitoredItemId;
        const UA_UInt32 subscriptionId = m_subscriptionId;
        auto handler = [=](QOpen62541Subscription *sub, const UA_SetTriggeringResponse *res) mutable {
            QHash<quint32, QOpcUa::UaStatusCode> failedItems;

            if (res->responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
                qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Modifying TriggeredItemIds failed with"
                                                      << UA_StatusCode_name(res->responseHeader.serviceResult);

                for (const auto &entry : std::as_const(itemsToAdd))
                    failedItems[entry] = QOpcUa::UaStatusCode(res->responseHeader.serviceResult);
                p.setFailedTriggeredItemsStatus(failedItems);
                p.setStatusCode(QOpcUa::UaStatusCode(res->responseHeader.serviceResult));
                emit backend->monitoringStatusChanged(handle, attr, item, p);
                return;
            }

            QSet<quint32> newTriggeredItemIds = triggeredItemIds;
            for (size_t i = 0; i < res->addResultsSize && i < size_t(itemsToAdd.size()); ++i) {
                if (res->addResults[i] != UA_STATUSCODE_GOOD) {
                    qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Failed to add trigger link" << triggeringItemId
                                                          << "->" << itemsToAdd.at(i) << "on subscription" << subscriptionId
                                                          << "with status"
                                                          << UA_StatusCode_name(res->addResults[i]);
                    failedItems.insert(itemsToAdd.at(i), QOpcUa::UaStatusCode(res->addResults[i]));
                    newTriggeredItemIds.remove(itemsToAdd.at(i));
                }
            }

            if (MonitoredItem *current = sub ? sub->m_items.value(itemKey) : nullptr)
                current->parameters.setTriggeredItemIds(newTriggeredItemIds);
            p.setStatusCode(QOpcUa::UaStatusCode::Good);
            p.setTriggeredItemIds(newTriggeredItemIds);
            p.setFailedTriggeredItemsStatus(failedItems);
            emit backend->monitoringStatusChanged(handle, attr, item, p);
        };
        if (result != UA_STATUSCODE_GOOD) {
            UA_SetTriggeringResponse failed;
            UA_SetTriggeringResponse_init(&failed);
            failed.responseHeader.serviceResult = result;
            handler(this, &failed);
            return;
        }
        addOperationRequest(requestId, [handler](QOpen62541Subscription *sub, void *response) mutable {
            handler(sub, static_cast<UA_SetTriggeringResponse *>(response));
        });
        m_backend->triggerIterateClient();
        return;
    }

    if (modifySubscriptionParameters(monItem, item, value))
        return;
    if (modifyMonitoredItemParameters(monItem, item, value))
        return;

    qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Modifying" << item << "is not implemented";
    p.setStatusCode(QOpcUa::UaStatusCode::BadNotImplemented);
    emit m_backend->monitoringStatusChanged(handle, attr, item, p);
}

void QOpen62541Subscription::monitoredValueUpdated(UA_UInt32 monId, UA_DataValue *value)
{
    auto item = m_itemIdToItemMapping.constFind(monId);
    // A monitored item disabled already has no more notifications, also
    // while its deletion waits for the operations before it.
    if (item == m_itemIdToItemMapping.constEnd() || item.value()->removeRequested)
        return;
    QOpcUaReadResult res;

    if (!value || value == UA_EMPTY_ARRAY_SENTINEL) {
        res.setStatusCode(QOpcUa::UaStatusCode::Good);
        emit m_backend->dataChangeOccurred(item.value()->handle, res);
        return;
    }

    res.setValue(QOpen62541ValueConverter::toQVariant(value->value));
    res.setAttribute(item.value()->attr);
    if (value->hasServerTimestamp)
        res.setServerTimestamp(QOpen62541ValueConverter::scalarToQt<QDateTime, UA_DateTime>(&value->serverTimestamp));
    if (value->hasSourceTimestamp)
        res.setSourceTimestamp(QOpen62541ValueConverter::scalarToQt<QDateTime, UA_DateTime>(&value->sourceTimestamp));
    res.setStatusCode(value->hasStatus ? QOpcUa::UaStatusCode(value->status) : QOpcUa::UaStatusCode::Good);
    emit m_backend->dataChangeOccurred(item.value()->handle, res);
}

void QOpen62541Subscription::sendTimeoutNotification()
{
    m_timeout = true;
    emit timeout(m_subscriptionId);
}

void QOpen62541Subscription::eventReceived(UA_UInt32 monId, QVariantList list)
{
    auto item = m_itemIdToItemMapping.constFind(monId);
    // A monitored item disabled already has no more notifications, also
    // while its deletion waits for the operations before it.
    if (item == m_itemIdToItemMapping.constEnd() || item.value()->removeRequested)
        return;
    emit m_backend->eventOccurred(item.value()->handle, list);
}

double QOpen62541Subscription::interval() const
{
    return m_interval;
}

UA_UInt32 QOpen62541Subscription::subscriptionId() const
{
    return m_subscriptionId;
}

int QOpen62541Subscription::monitoredItemsCount() const
{
    return m_items.size();
}

quint64 QOpen62541Subscription::key() const
{
    return m_key;
}

bool QOpen62541Subscription::isActive() const
{
    return m_active;
}

QOpcUaMonitoringParameters::SubscriptionType QOpen62541Subscription::shared() const
{
    return m_shared;
}

QOpen62541Subscription::MonitoredItem *QOpen62541Subscription::getItemForAttribute(quint64 nodeHandle, QOpcUa::NodeAttribute attr)
{
    auto nodeEntry = m_nodeHandleToItemMapping.constFind(nodeHandle);

    if (nodeEntry == m_nodeHandleToItemMapping.constEnd())
        return nullptr;

    auto item = nodeEntry->constFind(attr);
    if (item == nodeEntry->constEnd())
        return nullptr;

    return item.value();
}

UA_ExtensionObject QOpen62541Subscription::createFilter(const QVariant &filterData)
{
    UA_ExtensionObject obj;
    UA_ExtensionObject_init(&obj);

    if (filterData.canConvert<QOpcUaMonitoringParameters::DataChangeFilter>()) {
        createDataChangeFilter(filterData.value<QOpcUaMonitoringParameters::DataChangeFilter>(), &obj);
        return obj;
    }

    if (filterData.canConvert<QOpcUaMonitoringParameters::EventFilter>()) {
        QOpen62541ValueConverter::eventFilterToUa(filterData.value<QOpcUaMonitoringParameters::EventFilter>(), &obj);
        return obj;
    }

    if (filterData.isValid())
        qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not create filter, invalid input.";

    return obj;
}

void QOpen62541Subscription::createDataChangeFilter(const QOpcUaMonitoringParameters::DataChangeFilter &filter, UA_ExtensionObject *out)
{
    UA_DataChangeFilter *uaFilter = UA_DataChangeFilter_new();
    uaFilter->deadbandType = static_cast<UA_UInt32>(filter.deadbandType());
    uaFilter->deadbandValue = filter.deadbandValue();
    uaFilter->trigger = static_cast<UA_DataChangeTrigger>(filter.trigger());
    out->encoding = UA_EXTENSIONOBJECT_DECODED;
    out->content.decoded.type = &UA_TYPES[UA_TYPES_DATACHANGEFILTER];
    out->content.decoded.data = uaFilter;
}

QOpcUaEventFilterResult QOpen62541Subscription::convertEventFilterResult(const UA_ExtensionObject *obj)
{
    QOpcUaEventFilterResult result;

    if (!obj)
        return result;

    if (obj->encoding == UA_EXTENSIONOBJECT_DECODED && obj->content.decoded.type == &UA_TYPES[UA_TYPES_EVENTFILTERRESULT]) {
        const UA_EventFilterResult *filterResult = static_cast<const UA_EventFilterResult *>(obj->content.decoded.data);

        for (size_t i = 0; i < filterResult->selectClauseResultsSize; ++i)
            result.selectClauseResultsRef().append(static_cast<QOpcUa::UaStatusCode>(filterResult->selectClauseResults[i]));

        for (size_t i = 0; i < filterResult->whereClauseResult.elementResultsSize; ++i) {
            QOpcUaContentFilterElementResult temp;
            temp.setStatusCode(static_cast<QOpcUa::UaStatusCode>(filterResult->whereClauseResult.elementResults[i].statusCode));
            for (size_t j = 0; j < filterResult->whereClauseResult.elementResults[i].operandStatusCodesSize; ++j)
                temp.operandStatusCodesRef().append(static_cast<QOpcUa::UaStatusCode>(
                                                        filterResult->whereClauseResult.elementResults[i].operandStatusCodes[j]));
            result.whereClauseResultsRef().append(temp);
        }
    }

    return result;
}

bool QOpen62541Subscription::modifySubscriptionParameters(MonitoredItem *monItem, const QOpcUaMonitoringParameters::Parameter &item, const QVariant &value)
{
    const quint64 nodeHandle = monItem->handle;
    const QOpcUa::NodeAttribute attr = monItem->attr;

    UA_ModifySubscriptionRequest req;
    UA_ModifySubscriptionRequest_init(&req);
    req.subscriptionId = m_subscriptionId;
    req.requestedPublishingInterval = m_interval;
    req.requestedLifetimeCount = m_lifetimeCount;
    req.requestedMaxKeepAliveCount = m_maxKeepaliveCount;
    req.maxNotificationsPerPublish = m_maxNotificationsPerPublish;

    bool match = true;

    switch (item) {
    case QOpcUaMonitoringParameters::Parameter::PublishingInterval: {
        bool ok;
        req.requestedPublishingInterval = value.toDouble(&ok);
        if (!ok) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not modify PublishingInterval, value is not a double";
            QOpcUaMonitoringParameters p;
            p.setStatusCode(QOpcUa::UaStatusCode::BadTypeMismatch);
            emit m_backend->monitoringStatusChanged(nodeHandle, attr, item, p);
            return true;
        }
        break;
    }
    case QOpcUaMonitoringParameters::Parameter::LifetimeCount: {
        bool ok;
        req.requestedLifetimeCount = value.toUInt(&ok);
        if (!ok) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not modify LifetimeCount, value is not an integer";
            QOpcUaMonitoringParameters p;
            p.setStatusCode(QOpcUa::UaStatusCode::BadTypeMismatch);
            emit m_backend->monitoringStatusChanged(nodeHandle, attr, item, p);
            return true;
        }
        break;
    }
    case QOpcUaMonitoringParameters::Parameter::MaxKeepAliveCount: {
        bool ok;
        req.requestedMaxKeepAliveCount = value.toUInt(&ok);
        if (!ok) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not modify MaxKeepAliveCount, value is not an integer";
            QOpcUaMonitoringParameters p;
            p.setStatusCode(QOpcUa::UaStatusCode::BadTypeMismatch);
            emit m_backend->monitoringStatusChanged(nodeHandle, attr, item, p);
            return true;
        }
        break;
    }
    case QOpcUaMonitoringParameters::Parameter::Priority: {
        bool ok;
        req.priority = value.toUInt(&ok);
        if (!ok) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not modify Priority, value is not an integer";
            QOpcUaMonitoringParameters p;
            p.setStatusCode(QOpcUa::UaStatusCode::BadTypeMismatch);
            emit m_backend->monitoringStatusChanged(nodeHandle, attr, item, p);
            return true;
        }
        break;
    }
    case QOpcUaMonitoringParameters::Parameter::MaxNotificationsPerPublish: {
        bool ok;
        req.maxNotificationsPerPublish = value.toUInt(&ok);
        if (!ok) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not modify MaxNotificationsPerPublish, value is not an integer";
            QOpcUaMonitoringParameters p;
            p.setStatusCode(QOpcUa::UaStatusCode::BadTypeMismatch);
            emit m_backend->monitoringStatusChanged(nodeHandle, attr, item, p);
            return true;
        }
        break;
    }
    default:
        match = false;
        break;
    }

    if (match) {
        UA_UInt32 requestId = 0;
        const UA_StatusCode result = UA_Client_Subscriptions_modify_async(m_backend->m_uaclient, req,
                                                                          subscriptionResponseCallback<UA_ModifySubscriptionResponse>,
                                                                          m_backend, &requestId);
        Open62541AsyncBackend *backend = m_backend;
        const auto failed = [=](UA_StatusCode status) {
            QOpcUaMonitoringParameters p;
            p.setStatusCode(static_cast<QOpcUa::UaStatusCode>(status));
            emit backend->monitoringStatusChanged(nodeHandle, attr, item, p);
        };
        if (result != UA_STATUSCODE_GOOD) {
            failed(result);
            return true;
        }
        addOperationRequest(requestId, [=](QOpen62541Subscription *sub, void *response) {
            const auto res = static_cast<UA_ModifySubscriptionResponse *>(response);
            if (res->responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
                failed(res->responseHeader.serviceResult);
                return;
            }
            if (!sub) {
                // Deleted meanwhile: only the caller gets the result.
                QOpcUaMonitoringParameters p;
                p.setStatusCode(QOpcUa::UaStatusCode::Good);
                p.setPublishingInterval(res->revisedPublishingInterval);
                p.setLifetimeCount(res->revisedLifetimeCount);
                p.setMaxKeepAliveCount(res->revisedMaxKeepAliveCount);
                emit backend->monitoringStatusChanged(nodeHandle, attr, item, p);
                return;
            }
            sub->subscriptionModified(item, value, res);
        });
        m_backend->triggerIterateClient();
        return true;
    }
    return false;
}

void QOpen62541Subscription::subscriptionModified(QOpcUaMonitoringParameters::Parameter item, const QVariant &value,
                                                  const UA_ModifySubscriptionResponse *res)
{
    QOpcUaMonitoringParameters::Parameters changed = item;
    if (!QtPrivate::fuzzyCompare(res->revisedPublishingInterval, m_interval))
        changed |= QOpcUaMonitoringParameters::Parameter::PublishingInterval;
    if (res->revisedLifetimeCount != m_lifetimeCount)
        changed |= QOpcUaMonitoringParameters::Parameter::LifetimeCount;
    if (res->revisedMaxKeepAliveCount != m_maxKeepaliveCount)
        changed |= QOpcUaMonitoringParameters::Parameter::MaxKeepAliveCount;

    m_lifetimeCount = res->revisedLifetimeCount;
    m_maxKeepaliveCount = res->revisedMaxKeepAliveCount;
    m_interval = res->revisedPublishingInterval;
    if (item == QOpcUaMonitoringParameters::Parameter::Priority)
        m_priority = value.toUInt();
    if (item == QOpcUaMonitoringParameters::Parameter::MaxNotificationsPerPublish)
        m_maxNotificationsPerPublish = value.toUInt();

    QOpcUaMonitoringParameters p;
    p.setStatusCode(QOpcUa::UaStatusCode::Good);
    p.setPublishingInterval(m_interval);
    p.setLifetimeCount(m_lifetimeCount);
    p.setMaxKeepAliveCount(m_maxKeepaliveCount);
    p.setPriority(m_priority);
    p.setMaxNotificationsPerPublish(m_maxNotificationsPerPublish);

    for (auto it : std::as_const(m_itemIdToItemMapping))
        emit m_backend->monitoringStatusChanged(it->handle, it->attr, changed, p);
}

bool QOpen62541Subscription::modifyMonitoredItemParameters(MonitoredItem *monItem, const QOpcUaMonitoringParameters::Parameter &item, const QVariant &value)
{
    const quint64 nodeHandle = monItem->handle;
    const QOpcUa::NodeAttribute attr = monItem->attr;
    QOpcUaMonitoringParameters p = monItem->parameters;

    UA_ModifyMonitoredItemsRequest req;
    UA_ModifyMonitoredItemsRequest_init(&req);
    UaDeleter<UA_ModifyMonitoredItemsRequest> requestDeleter(&req, UA_ModifyMonitoredItemsRequest_clear);
    req.subscriptionId = m_subscriptionId;
    req.itemsToModifySize = 1;
    req.itemsToModify = UA_MonitoredItemModifyRequest_new();
    UA_MonitoredItemModifyRequest_init(req.itemsToModify);
    req.itemsToModify->monitoredItemId = monItem->monitoredItemId;
    req.itemsToModify->requestedParameters.discardOldest = monItem->parameters.discardOldest();
    req.itemsToModify->requestedParameters.queueSize = monItem->parameters.queueSize();
    req.itemsToModify->requestedParameters.samplingInterval = monItem->parameters.samplingInterval();
    req.itemsToModify->monitoredItemId = monItem->monitoredItemId;
    req.itemsToModify->requestedParameters.clientHandle = monItem->clientHandle;

    bool match = true;

    switch (item) {
    case QOpcUaMonitoringParameters::Parameter::DiscardOldest: {
        if (value.metaType().id() != QMetaType::Bool) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not modify DiscardOldest, value is not a bool";
            p.setStatusCode(QOpcUa::UaStatusCode::BadTypeMismatch);
            emit m_backend->monitoringStatusChanged(nodeHandle, attr, item, p);
            return true;
        }
        req.itemsToModify->requestedParameters.discardOldest = value.toBool();
        break;
    }
    case QOpcUaMonitoringParameters::Parameter::QueueSize: {
        if (value.metaType().id() != QMetaType::UInt) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not modify QueueSize, value is not an integer";
            p.setStatusCode(QOpcUa::UaStatusCode::BadTypeMismatch);
            emit m_backend->monitoringStatusChanged(nodeHandle, attr, item, p);
            return true;
        }
        req.itemsToModify->requestedParameters.queueSize = value.toUInt();
        break;
    }
    case QOpcUaMonitoringParameters::Parameter::SamplingInterval: {
        if (value.metaType().id() != QMetaType::Double) {
            qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not modify SamplingInterval, value is not a double";
            p.setStatusCode(QOpcUa::UaStatusCode::BadTypeMismatch);
            emit m_backend->monitoringStatusChanged(nodeHandle, attr, item, p);
            return true;
        }
        req.itemsToModify->requestedParameters.samplingInterval = value.toDouble();
        break;
    }
    case QOpcUaMonitoringParameters::Parameter::Filter: {
        UA_ExtensionObject filter = createFilter(value);
        if (filter.content.decoded.data)
            req.itemsToModify->requestedParameters.filter = filter;
        else {
            qCDebug(QT_OPCUA_PLUGINS_OPEN62541) << "Unable to modify filter, filter creation failed";
            p.setStatusCode(QOpcUa::UaStatusCode::BadInternalError);
            emit m_backend->monitoringStatusChanged(nodeHandle, attr, item, p);
            return true;
        }
        break;
    }
    default:
        match = false;
        break;
    }

    if (match) {
        if (item != QOpcUaMonitoringParameters::Parameter::Filter && p.filter().isValid()) {
            UA_ExtensionObject filter = createFilter(monItem->parameters.filter());
            if (filter.content.decoded.data)
                req.itemsToModify->requestedParameters.filter = filter;
            else {
                qCWarning(QT_OPCUA_PLUGINS_OPEN62541) << "Could not modify monitored item, filter creation failed";
                p.setStatusCode(QOpcUa::UaStatusCode::BadInternalError);
                emit m_backend->monitoringStatusChanged(nodeHandle, attr, item, p);
                return true;
            }
        }

        UA_UInt32 requestId = 0;
        const UA_StatusCode result = UA_Client_MonitoredItems_modify_async(m_backend->m_uaclient, req,
                                                                           subscriptionResponseCallback<UA_ModifyMonitoredItemsResponse>,
                                                                           m_backend, &requestId);
        if (result != UA_STATUSCODE_GOOD) {
            p.setStatusCode(static_cast<QOpcUa::UaStatusCode>(result));
            emit m_backend->monitoringStatusChanged(nodeHandle, attr, item, p);
            return true;
        }
        Open62541AsyncBackend *backend = m_backend;
        const quint64 itemKey = monItem->key;
        addOperationRequest(requestId, [=](QOpen62541Subscription *sub, void *response) mutable {
            const auto res = static_cast<UA_ModifyMonitoredItemsResponse *>(response);
            const UA_StatusCode status = res->responseHeader.serviceResult != UA_STATUSCODE_GOOD
                    ? res->responseHeader.serviceResult
                    : (res->resultsSize ? res->results[0].statusCode : UA_STATUSCODE_BADUNEXPECTEDERROR);
            if (status != UA_STATUSCODE_GOOD) {
                p.setStatusCode(static_cast<QOpcUa::UaStatusCode>(status));
                emit backend->monitoringStatusChanged(nodeHandle, attr, item, p);
                return;
            }
            // Start from the item as it is now: an answer to another modification may have come meanwhile.
            MonitoredItem *current = sub ? sub->m_items.value(itemKey) : nullptr;
            if (current)
                p = current->parameters;
            p.setStatusCode(QOpcUa::UaStatusCode::Good);
            QOpcUaMonitoringParameters::Parameters changed = item;
            if (!QtPrivate::fuzzyCompare(p.samplingInterval(), res->results[0].revisedSamplingInterval)) {
                p.setSamplingInterval(res->results[0].revisedSamplingInterval);
                changed |= QOpcUaMonitoringParameters::Parameter::SamplingInterval;
            }
            if (p.queueSize() != res->results[0].revisedQueueSize) {
                p.setQueueSize(res->results[0].revisedQueueSize);
                changed |= QOpcUaMonitoringParameters::Parameter::QueueSize;
            }

            if (item == QOpcUaMonitoringParameters::Parameter::DiscardOldest) {
                p.setDiscardOldest(value.toBool());
                changed |= QOpcUaMonitoringParameters::Parameter::DiscardOldest;
            }

            if (item == QOpcUaMonitoringParameters::Parameter::Filter) {
                changed |= QOpcUaMonitoringParameters::Parameter::Filter;
                if (value.canConvert<QOpcUaMonitoringParameters::DataChangeFilter>())
                    p.setFilter(value.value<QOpcUaMonitoringParameters::DataChangeFilter>());
                else if (value.canConvert<QOpcUaMonitoringParameters::EventFilter>())
                    p.setFilter(value.value<QOpcUaMonitoringParameters::EventFilter>());
                if (res->results[0].filterResult.content.decoded.type == &UA_TYPES[UA_TYPES_EVENTFILTERRESULT])
                    p.setFilterResult(convertEventFilterResult(&res->results[0].filterResult));
            }

            emit backend->monitoringStatusChanged(nodeHandle, attr, changed, p);

            if (current)
                current->parameters = p;
        });
        m_backend->triggerIterateClient();
        return true;
    }
    return false;
}

QT_END_NAMESPACE
