{{/*
The release's name, or <release>-jolt when it doesn't contain jolt.
*/}}
{{- define "jolt.fullname" -}}
{{- if contains "jolt" .Release.Name -}}
{{- .Release.Name -}}
{{- else -}}
{{- printf "%s-jolt" .Release.Name -}}
{{- end -}}
{{- end -}}

{{- define "jolt.labels" -}}
app.kubernetes.io/name: jolt
app.kubernetes.io/instance: {{ .Release.Name }}
app.kubernetes.io/version: {{ .Chart.AppVersion | quote }}
app.kubernetes.io/managed-by: {{ .Release.Service }}
helm.sh/chart: {{ printf "%s-%s" .Chart.Name .Chart.Version }}
{{- end -}}

{{/* The selector labels of a component: (dict "ctx" . "component" "scheduler") */}}
{{- define "jolt.selector" -}}
app.kubernetes.io/name: jolt
app.kubernetes.io/instance: {{ .ctx.Release.Name }}
app.kubernetes.io/component: {{ .component }}
{{- end -}}

{{/* An image reference: (dict "repository" ... "tag" ... "digest" ...) */}}
{{- define "jolt.imageRef" -}}
{{- if .digest -}}
{{- printf "%s:%s@%s" .repository .tag .digest -}}
{{- else -}}
{{- printf "%s:%s" .repository .tag -}}
{{- end -}}
{{- end -}}

{{/* The servers' image. */}}
{{- define "jolt.image" -}}
{{- include "jolt.imageRef" (dict "repository" .Values.image.repository "tag" (.Values.image.tag | default .Chart.AppVersion) "digest" .Values.image.digest) -}}
{{- end -}}

{{/* The workers' image, each part defaulting to the servers'. */}}
{{- define "jolt.workerImage" -}}
{{- $w := .Values.workers.image | default dict -}}
{{- include "jolt.imageRef" (dict "repository" ($w.repository | default .Values.image.repository) "tag" ($w.tag | default .Values.image.tag | default .Chart.AppVersion) "digest" ($w.digest | default .Values.image.digest)) -}}
{{- end -}}

{{/*
A setting's value as a configuration file writes it (DIST-004, CACHE-003,
DIST-002 rule 2): a string as it is, so that a duration or size is written
as the DSL writes it (300 s, 2 TiB); a number as it is; a list of strings as
a list of string literals.
*/}}
{{- define "jolt.settingValue" -}}
{{- if kindIs "slice" . -}}
[{{ range $i, $s := . }}{{ if $i }}, {{ end }}{{ $s | toString | quote }}{{ end }}]
{{- else if kindIs "float64" . -}}
{{- if eq (floor .) . -}}{{ int64 . }}{{- else -}}{{ . }}{{- end -}}
{{- else -}}
{{- . | toString -}}
{{- end -}}
{{- end -}}

{{/* The settings of a block, sorted by key, each on a line. */}}
{{- define "jolt.settings" -}}
{{- range $k, $v := . }}
  {{ $k }} = {{ include "jolt.settingValue" $v }}
{{- end -}}
{{- end -}}

{{- define "jolt.schedulerConf" -}}
scheduler {
  listen = ":9091"
  certificate = "/etc/jolt/tls/tls.crt"
  key = "/etc/jolt/tls/tls.key"
  token_store = "/var/lib/jolt/scheduler/token-store"
{{- include "jolt.settings" (.Values.scheduler.settings | default dict) }}
}
{{- end -}}

{{- define "jolt.cacheConf" -}}
cache {
  listen = ":9090"
  storage = "/var/lib/jolt/cache"
  certificate = "/etc/jolt/tls/tls.crt"
  key = "/etc/jolt/tls/tls.key"
  token_store = "/var/lib/jolt/cache/token-store"
{{- include "jolt.settings" (.Values.cache.settings | default dict) }}
}
{{- end -}}

{{- define "jolt.schedulerUrl" -}}
{{- .Values.workers.schedulerUrl | default (printf "https://%s-scheduler.%s.svc:9091" (include "jolt.fullname" .) .Release.Namespace) -}}
{{- end -}}

{{- define "jolt.cacheUrl" -}}
{{- .Values.workers.cacheUrl | default (printf "https://%s-cache.%s.svc:9090" (include "jolt.fullname" .) .Release.Namespace) -}}
{{- end -}}

{{- define "jolt.workerConf" -}}
worker {
  scheduler = {{ include "jolt.schedulerUrl" . | quote }}
  cache = {{ include "jolt.cacheUrl" . | quote }}
{{- if (.Values.workers.ca | default dict).secretName }}
  ca = "/etc/jolt/ca/ca.crt"
{{- end }}
  token_file = "/etc/jolt/token/token"
  cache_dir = "/var/lib/jolt/worker"
{{- include "jolt.settings" (.Values.workers.settings | default dict) }}
}
{{- end -}}

{{/*
The tokens the servers import at every start (SEC-001 rule 6), the worker
token first: each a dict of secretName, key and role.
*/}}
{{- define "jolt.imports" -}}
{{- $out := list -}}
{{- if .Values.workers.tokenSecret.secretName -}}
{{- $out = append $out (dict "secretName" .Values.workers.tokenSecret.secretName "key" (.Values.workers.tokenSecret.key | default "token") "role" "worker") -}}
{{- end -}}
{{- range .Values.tokens -}}
{{- $out = append $out (dict "secretName" .secretName "key" (.key | default "token") "role" .role) -}}
{{- end -}}
{{- toJson $out -}}
{{- end -}}

{{/*
The security context of every container of the servers' pods.
*/}}
{{- define "jolt.serverContainerSecurity" -}}
allowPrivilegeEscalation: false
readOnlyRootFilesystem: true
capabilities:
  drop: ["ALL"]
seccompProfile:
  type: RuntimeDefault
{{- end -}}

{{/*
A server's pod spec, after its StatefulSet's metadata: (dict "ctx" . "name"
"scheduler" "conf" "scheduler.conf" "state" "/var/lib/jolt/scheduler"
"args" (list "scheduler") "check" (list "scheduler" "check") "grace" 30
"values" .Values.scheduler).
*/}}
{{- define "jolt.serverPod" -}}
{{- $ctx := .ctx -}}
{{- $conf := printf "/etc/jolt/%s" .conf -}}
{{- $imports := include "jolt.imports" $ctx | fromJsonArray -}}
securityContext:
  runAsUser: 65532
  runAsGroup: 65532
  fsGroup: 65532
  runAsNonRoot: true
terminationGracePeriodSeconds: {{ .grace }}
{{- with $ctx.Values.imagePullSecrets }}
imagePullSecrets:
  {{- toYaml . | nindent 2 }}
{{- end }}
initContainers:
{{- range $i, $t := $imports }}
  - name: import-token-{{ $i }}
    image: {{ include "jolt.image" $ctx }}
    imagePullPolicy: {{ $ctx.Values.image.pullPolicy }}
    command: ["/usr/bin/jolt"]
    args: ["token", "--config", {{ $conf | quote }}, "import", "--role", {{ $t.role | quote }}, "--if-absent", "--file", "/etc/jolt/import/token"]
    securityContext:
      {{- include "jolt.serverContainerSecurity" $ctx | nindent 6 }}
    volumeMounts:
      - name: config
        mountPath: /etc/jolt
        readOnly: true
      - name: tls
        mountPath: /etc/jolt/tls
        readOnly: true
      - name: import-{{ $i }}
        mountPath: /etc/jolt/import
        readOnly: true
      - name: state
        mountPath: {{ $.state }}
{{- end }}
containers:
  - name: {{ .name }}
    image: {{ include "jolt.image" $ctx }}
    imagePullPolicy: {{ $ctx.Values.image.pullPolicy }}
    command: ["/usr/bin/jolt"]
    args: {{ concat .args (list "--config" $conf) | toJson }}
    ports:
      - name: grpc
        containerPort: {{ .port }}
        protocol: TCP
    startupProbe:
      exec:
        command: {{ concat (list "/usr/bin/jolt") .check (list "--config" $conf) | toJson }}
      periodSeconds: 10
      failureThreshold: 60
    readinessProbe:
      exec:
        command: {{ concat (list "/usr/bin/jolt") .check (list "--config" $conf) | toJson }}
      periodSeconds: 10
    livenessProbe:
      exec:
        command: {{ concat (list "/usr/bin/jolt") .check (list "--config" $conf) | toJson }}
      periodSeconds: 10
      failureThreshold: 3
    {{- with .values.resources }}
    resources:
      {{- toYaml . | nindent 6 }}
    {{- end }}
    securityContext:
      {{- include "jolt.serverContainerSecurity" $ctx | nindent 6 }}
    volumeMounts:
      - name: config
        mountPath: /etc/jolt
        readOnly: true
      - name: tls
        mountPath: /etc/jolt/tls
        readOnly: true
      - name: state
        mountPath: {{ .state }}
volumes:
  - name: config
    configMap:
      name: {{ include "jolt.fullname" $ctx }}-{{ .name }}
  - name: tls
    secret:
      secretName: {{ $ctx.Values.tls.secretName }}
{{- range $i, $t := $imports }}
  - name: import-{{ $i }}
    secret:
      secretName: {{ $t.secretName }}
      items:
        - key: {{ $t.key }}
          path: token
          mode: 0400
{{- end }}
{{- end -}}

{{/* A server's StatefulSet's volume claim template of its state. */}}
{{- define "jolt.stateClaim" -}}
- metadata:
    name: state
  spec:
    accessModes: ["ReadWriteOnce"]
    {{- with .persistence.storageClass }}
    storageClassName: {{ . }}
    {{- end }}
    resources:
      requests:
        storage: {{ .persistence.size }}
{{- end -}}

{{/*
Fails on values the chart can't deploy (DIST-010 rule 18), naming the value.
*/}}
{{- define "jolt.validate" -}}
{{- $v := .Values -}}
{{- $servers := or $v.scheduler.enabled $v.cache.enabled -}}
{{- if and $servers (not $v.tls.secretName) -}}
{{- fail "tls.secretName isn't set: it names the Secret of type kubernetes.io/tls of the scheduler and the shared cache" -}}
{{- end -}}
{{- if and $v.workers.enabled (not $v.workers.tokenSecret.secretName) -}}
{{- fail "workers.tokenSecret.secretName isn't set: it names the Secret of the worker token" -}}
{{- end -}}
{{- range $i, $t := $v.tokens -}}
{{- if not $t.secretName -}}
{{- fail (printf "tokens[%d].secretName isn't set: it names the Secret of the token" $i) -}}
{{- end -}}
{{- if not (has $t.role (list "developer" "ci" "worker")) -}}
{{- fail (printf "tokens[%d].role is %q: a token's role is developer, ci or worker" $i (toString $t.role)) -}}
{{- end -}}
{{- end -}}
{{- $allowed := dict "scheduler" (list "retention" "worker_timeout" "no_worker_wait" "max_returns" "heartbeat") "cache" (list "size_limit" "min_free") "workers" (list "cache_size" "cpus" "memory_threshold" "nix_caches" "nix_store_size") -}}
{{- range $component, $keys := $allowed -}}
{{- range $k, $_ := (index $v $component).settings | default dict -}}
{{- if not (has $k $keys) -}}
{{- fail (printf "%s.settings has the key %q, which the chart doesn't take: its keys are %s" $component $k (join ", " $keys)) -}}
{{- end -}}
{{- end -}}
{{- end -}}
{{- if $v.workers.enabled -}}
{{- if and (not $v.scheduler.enabled) (not $v.workers.schedulerUrl) -}}
{{- fail "workers.schedulerUrl isn't set: the workers need the url of the scheduler, which scheduler.enabled = false doesn't deploy" -}}
{{- end -}}
{{- if and (not $v.cache.enabled) (not $v.workers.cacheUrl) -}}
{{- fail "workers.cacheUrl isn't set: the workers need the url of the shared cache, which cache.enabled = false doesn't deploy" -}}
{{- end -}}
{{- end -}}
{{- range $name := list "schedulerUrl" "cacheUrl" -}}
{{- $url := index $v.workers $name -}}
{{- if and $url (not (regexMatch "^https://[^/?#\\s]+" (toString $url))) -}}
{{- fail (printf "workers.%s is %q, which isn't an https url" $name (toString $url)) -}}
{{- end -}}
{{- end -}}
{{- $digests := dict "image.digest" $v.image.digest "workers.image.digest" ($v.workers.image | default dict).digest -}}
{{- range $name, $d := $digests -}}
{{- if and $d (not (regexMatch "^sha256:[0-9a-f]{64}$" (toString $d))) -}}
{{- fail (printf "%s is %q, which isn't sha256: and 64 lower-case hexadecimal characters" $name (toString $d)) -}}
{{- end -}}
{{- end -}}
{{- $aa := toString $v.workers.appArmorProfile -}}
{{- if not (or (eq $aa "Unconfined") (regexMatch "^Localhost/[^/\\s]+$" $aa)) -}}
{{- fail (printf "workers.appArmorProfile is %q: it is Unconfined or Localhost/<profile>, such as Localhost/jolt" $aa) -}}
{{- end -}}
{{- $issuer := $v.tls.certManager.issuerRef | default dict -}}
{{- if $issuer -}}
{{- if not $issuer.name -}}
{{- fail "tls.certManager.issuerRef.name isn't set: it names cert-manager's Issuer or ClusterIssuer" -}}
{{- end -}}
{{- if and $issuer.kind (not (has $issuer.kind (list "Issuer" "ClusterIssuer"))) -}}
{{- fail (printf "tls.certManager.issuerRef.kind is %q: it is Issuer or ClusterIssuer" (toString $issuer.kind)) -}}
{{- end -}}
{{- end -}}
{{- range $i, $n := $v.tls.certManager.dnsNames -}}
{{- if not (regexMatch "^(\\*\\.)?([a-z0-9]([-a-z0-9]{0,61}[a-z0-9])?)(\\.[a-z0-9]([-a-z0-9]{0,61}[a-z0-9])?)*$" (toString $n)) -}}
{{- fail (printf "tls.certManager.dnsNames[%d] is %q, which isn't a DNS name" $i (toString $n)) -}}
{{- end -}}
{{- end -}}
{{- end -}}
