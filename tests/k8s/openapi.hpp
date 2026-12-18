// Test data of the Kubernetes rules (K8S-006): OpenAPI v3 documents trimmed
// from those Kubernetes v1.31 publishes in api/openapi-spec/v3 (the
// Deployment, its pod template and containers, Service, ObjectMeta and
// Quantity, with their names, $refs, formats and
// x-kubernetes-group-version-kind as Kubernetes writes them), and the
// CustomResourceDefinition of a ServiceMonitor.
#pragma once

namespace jolt::testing::k8s {

inline constexpr const char* AppsV1OpenApi = R"({
  "openapi": "3.0.0",
  "components": {"schemas": {
    "io.k8s.api.apps.v1.Deployment": {
      "type": "object",
      "properties": {
        "apiVersion": {"type": "string"}, "kind": {"type": "string"},
        "metadata": {"allOf": [{"$ref": "#/components/schemas/io.k8s.apimachinery.pkg.apis.meta.v1.ObjectMeta"}]},
        "spec": {"allOf": [{"$ref": "#/components/schemas/io.k8s.api.apps.v1.DeploymentSpec"}]}
      },
      "x-kubernetes-group-version-kind": [{"group": "apps", "kind": "Deployment", "version": "v1"}]
    },
    "io.k8s.api.apps.v1.DeploymentSpec": {
      "type": "object", "required": ["selector", "template"],
      "properties": {
        "replicas": {"type": "integer", "format": "int32"},
        "selector": {"type": "object", "properties": {"matchLabels": {"type": "object", "additionalProperties": {"type": "string"}}}},
        "template": {"type": "object", "properties": {"metadata": {"type": "object", "x-kubernetes-preserve-unknown-fields": true},
          "spec": {"allOf": [{"$ref": "#/components/schemas/io.k8s.api.core.v1.PodSpec"}]}}}
      }
    },
    "io.k8s.api.core.v1.PodSpec": {
      "type": "object", "required": ["containers"],
      "properties": {"containers": {"type": "array", "items": {"allOf": [{"$ref": "#/components/schemas/io.k8s.api.core.v1.Container"}]}},
                     "initContainers": {"type": "array", "items": {"allOf": [{"$ref": "#/components/schemas/io.k8s.api.core.v1.Container"}]}}}
    },
    "io.k8s.api.core.v1.Container": {
      "type": "object", "required": ["name"],
      "properties": {"name": {"type": "string"}, "image": {"type": "string"},
        "imagePullPolicy": {"type": "string", "enum": ["Always", "IfNotPresent", "Never"]},
        "ports": {"type": "array", "items": {"type": "object", "required": ["containerPort"],
          "properties": {"containerPort": {"type": "integer", "format": "int32"}, "name": {"type": "string"}}}},
        "resources": {"type": "object", "properties": {"limits": {"type": "object",
          "additionalProperties": {"allOf": [{"$ref": "#/components/schemas/io.k8s.apimachinery.pkg.api.resource.Quantity"}]}}}}}
    },
    "io.k8s.apimachinery.pkg.api.resource.Quantity": {"type": "string", "format": "quantity"},
    "io.k8s.apimachinery.pkg.apis.meta.v1.ObjectMeta": {
      "type": "object",
      "properties": {"name": {"type": "string"}, "namespace": {"type": "string"},
                     "labels": {"type": "object", "additionalProperties": {"type": "string"}}}
    }
  }}
})";

inline constexpr const char* ServiceMonitorCrd = R"(apiVersion: apiextensions.k8s.io/v1
kind: CustomResourceDefinition
metadata:
  name: servicemonitors.monitoring.coreos.com
spec:
  group: monitoring.coreos.com
  names: {kind: ServiceMonitor, plural: servicemonitors}
  scope: Namespaced
  versions:
    - name: v1
      served: true
      storage: true
      schema:
        openAPIV3Schema:
          type: object
          properties:
            apiVersion: {type: string}
            kind: {type: string}
            metadata: {type: object}
            spec:
              type: object
              properties:
                endpoints:
                  type: array
                  items: {type: object, x-kubernetes-preserve-unknown-fields: true}
)";

// api__v1_openapi.json: Service.
inline constexpr const char* CoreV1OpenApi = R"({
  "openapi": "3.0.0",
  "components": {"schemas": {
    "io.k8s.api.core.v1.Service": {
      "type": "object",
      "properties": {
        "apiVersion": {"type": "string"}, "kind": {"type": "string"},
        "metadata": {"allOf": [{"$ref": "#/components/schemas/io.k8s.apimachinery.pkg.apis.meta.v1.ObjectMeta"}]},
        "spec": {"allOf": [{"$ref": "#/components/schemas/io.k8s.api.core.v1.ServiceSpec"}]}
      },
      "x-kubernetes-group-version-kind": [{"group": "", "kind": "Service", "version": "v1"}]
    },
    "io.k8s.api.core.v1.ServiceSpec": {
      "type": "object",
      "properties": {
        "selector": {"type": "object", "additionalProperties": {"type": "string"}},
        "ports": {"type": "array", "items": {"allOf": [{"$ref": "#/components/schemas/io.k8s.api.core.v1.ServicePort"}]}}
      }
    },
    "io.k8s.api.core.v1.ServicePort": {
      "type": "object", "required": ["port"],
      "properties": {
        "port": {"type": "integer", "format": "int32"},
        "targetPort": {"allOf": [{"$ref": "#/components/schemas/io.k8s.apimachinery.pkg.util.intstr.IntOrString"}]}
      }
    },
    "io.k8s.apimachinery.pkg.util.intstr.IntOrString": {"type": "string", "format": "int-or-string"},
    "io.k8s.apimachinery.pkg.apis.meta.v1.ObjectMeta": {
      "type": "object",
      "properties": {"name": {"type": "string"}, "namespace": {"type": "string"},
                     "labels": {"type": "object", "additionalProperties": {"type": "string"}}}
    }
  }}
})";

}  // namespace jolt::testing::k8s
