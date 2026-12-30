{{/* Chart name, overridden by nameOverride. */}}
{{- define "bs3.name" -}}
{{- default .Chart.Name .Values.nameOverride | trunc 63 | trimSuffix "-" -}}
{{- end -}}

{{/* Fully qualified app name. */}}
{{- define "bs3.fullname" -}}
{{- if .Values.fullnameOverride -}}
{{- .Values.fullnameOverride | trunc 63 | trimSuffix "-" -}}
{{- else -}}
{{- $name := default .Chart.Name .Values.nameOverride -}}
{{- if contains $name .Release.Name -}}
{{- .Release.Name | trunc 63 | trimSuffix "-" -}}
{{- else -}}
{{- printf "%s-%s" .Release.Name $name | trunc 63 | trimSuffix "-" -}}
{{- end -}}
{{- end -}}
{{- end -}}

{{- define "bs3.chart" -}}
{{- printf "%s-%s" .Chart.Name .Chart.Version | replace "+" "_" | trunc 63 | trimSuffix "-" -}}
{{- end -}}

{{- define "bs3.labels" -}}
helm.sh/chart: {{ include "bs3.chart" . }}
app.kubernetes.io/name: {{ include "bs3.name" . }}
app.kubernetes.io/instance: {{ .Release.Name }}
app.kubernetes.io/version: {{ .Chart.AppVersion | quote }}
app.kubernetes.io/managed-by: {{ .Release.Service }}
{{- with .Values.commonLabels }}
{{ toYaml . }}
{{- end }}
{{- end -}}

{{- define "bs3.selectorLabels" -}}
app.kubernetes.io/name: {{ include "bs3.name" . }}
app.kubernetes.io/instance: {{ .Release.Name }}
{{- end -}}

{{- define "bs3.image" -}}
{{- printf "%s:%s" .Values.image.repository (.Values.image.tag | toString) -}}
{{- end -}}

{{- define "bs3.imagePullSecrets" -}}
{{- with .Values.imagePullSecrets -}}
imagePullSecrets:
{{- toYaml . | nindent 2 }}
{{- end -}}
{{- end -}}

{{/* Chart-managed credentials secret (or s3.existingSecret). */}}
{{- define "bs3.secretName" -}}
{{- if .Values.s3.existingSecret -}}
{{ .Values.s3.existingSecret }}
{{- else -}}
{{ include "bs3.fullname" . }}-credentials
{{- end -}}
{{- end -}}

{{/* Secret that carries the `token` key for /bs3/metrics bearer auth. */}}
{{- define "bs3.metricsSecretName" -}}
{{- if .Values.s3.metricsTokenSecret -}}
{{ .Values.s3.metricsTokenSecret }}
{{- else -}}
{{ include "bs3.secretName" . }}
{{- end -}}
{{- end -}}

{{/* In-cluster S3 endpoint. Plain HTTP; TLS ends at Caddy / Ingress. */}}
{{- define "bs3.s3Url" -}}
{{- printf "http://%s.%s.svc.cluster.local:%v" (include "bs3.fullname" .) .Release.Namespace .Values.s3.port -}}
{{- end -}}

{{/* "true" when maintenance CronJobs should render. */}}
{{- define "bs3.maintenanceEnabled" -}}
{{- if or .Values.csi.enabled .Values.csi.existingSecret .Values.maintenance.existingSecret .Values.maintenance.server -}}true{{- else -}}false{{- end -}}
{{- end -}}

{{/* CSI / Block environment. */}}
{{- define "bs3.blockEnv" -}}
{{- if and (empty .Values.csi.existingSecret) (not .Values.s3.enabled) -}}
{{- fail "csi.existingSecret is required when s3.enabled=false (there is no chart S3 Service to point at)" -}}
{{- end -}}
{{- if .Values.csi.existingSecret -}}
- name: BS3_SERVER
  valueFrom:
    secretKeyRef:
      name: {{ .Values.csi.existingSecret }}
      key: BS3_SERVER
- name: BS3_BUCKET
  valueFrom:
    secretKeyRef:
      name: {{ .Values.csi.existingSecret }}
      key: BS3_BUCKET
- name: BS3_PREFIX
  valueFrom:
    secretKeyRef:
      name: {{ .Values.csi.existingSecret }}
      key: BS3_PREFIX
      optional: true
- name: BS3_ACCESS_KEY
  valueFrom:
    secretKeyRef:
      name: {{ .Values.csi.existingSecret }}
      key: BS3_ACCESS_KEY
- name: BS3_SECRET_KEY
  valueFrom:
    secretKeyRef:
      name: {{ .Values.csi.existingSecret }}
      key: BS3_SECRET_KEY
- name: BS3_REGION
  valueFrom:
    secretKeyRef:
      name: {{ .Values.csi.existingSecret }}
      key: BS3_REGION
      optional: true
{{- else -}}
- name: BS3_SERVER
  value: {{ include "bs3.s3Url" . | quote }}
- name: BS3_BUCKET
  value: {{ .Values.csi.bucket | quote }}
- name: BS3_PREFIX
  value: {{ .Values.csi.prefix | quote }}
- name: BS3_ACCESS_KEY
  valueFrom:
    secretKeyRef:
      name: {{ include "bs3.secretName" . }}
      key: user
- name: BS3_SECRET_KEY
  valueFrom:
    secretKeyRef:
      name: {{ include "bs3.secretName" . }}
      key: password
- name: BS3_REGION
  value: {{ .Values.csi.region | quote }}
{{- end -}}
{{- end -}}

{{/* COSI driver environment. */}}
{{- define "bs3.cosiEnv" -}}
{{- if and (empty .Values.cosi.existingSecret) (not .Values.s3.enabled) -}}
{{- fail "cosi.existingSecret is required when s3.enabled=false (there is no chart S3 Service to point at)" -}}
{{- end -}}
{{- if .Values.cosi.existingSecret -}}
- name: BS3_SERVER
  valueFrom:
    secretKeyRef:
      name: {{ .Values.cosi.existingSecret }}
      key: BS3_SERVER
- name: BS3_ACCESS_KEY
  valueFrom:
    secretKeyRef:
      name: {{ .Values.cosi.existingSecret }}
      key: BS3_ACCESS_KEY
- name: BS3_SECRET_KEY
  valueFrom:
    secretKeyRef:
      name: {{ .Values.cosi.existingSecret }}
      key: BS3_SECRET_KEY
- name: BS3_REGION
  valueFrom:
    secretKeyRef:
      name: {{ .Values.cosi.existingSecret }}
      key: BS3_REGION
      optional: true
{{- else -}}
- name: BS3_SERVER
  value: {{ include "bs3.s3Url" . | quote }}
- name: BS3_ACCESS_KEY
  valueFrom:
    secretKeyRef:
      name: {{ include "bs3.secretName" . }}
      key: user
- name: BS3_SECRET_KEY
  valueFrom:
    secretKeyRef:
      name: {{ include "bs3.secretName" . }}
      key: password
- name: BS3_REGION
  value: {{ .Values.csi.region | quote }}
{{- end -}}
{{- end -}}

{{/* Maintenance CronJob environment. Honors maintenance.existingSecret and
     maintenance.server overrides before falling back to csi.existingSecret and
     the chart S3 Service + credentials Secret. */}}
{{- define "bs3.maintenanceEnv" -}}
{{- $secret := "" }}
{{- if .Values.maintenance.existingSecret }}
{{- $secret = .Values.maintenance.existingSecret }}
{{- else if .Values.csi.existingSecret }}
{{- $secret = .Values.csi.existingSecret }}
{{- end }}
{{- if and (not $secret) (not .Values.maintenance.server) (not .Values.s3.enabled) -}}
{{- fail "maintenance.server or an existingSecret (maintenance.existingSecret / csi.existingSecret) is required when s3.enabled=false" -}}
{{- end -}}
{{- if $secret -}}
{{- if .Values.maintenance.server }}
- name: BS3_SERVER
  value: {{ .Values.maintenance.server | quote }}
{{- else }}
- name: BS3_SERVER
  valueFrom:
    secretKeyRef:
      name: {{ $secret }}
      key: BS3_SERVER
{{- end }}
- name: BS3_BUCKET
  valueFrom:
    secretKeyRef:
      name: {{ $secret }}
      key: BS3_BUCKET
- name: BS3_PREFIX
  valueFrom:
    secretKeyRef:
      name: {{ $secret }}
      key: BS3_PREFIX
      optional: true
- name: BS3_ACCESS_KEY
  valueFrom:
    secretKeyRef:
      name: {{ $secret }}
      key: BS3_ACCESS_KEY
- name: BS3_SECRET_KEY
  valueFrom:
    secretKeyRef:
      name: {{ $secret }}
      key: BS3_SECRET_KEY
- name: BS3_REGION
  valueFrom:
    secretKeyRef:
      name: {{ $secret }}
      key: BS3_REGION
      optional: true
{{- else -}}
- name: BS3_SERVER
  value: {{ default (include "bs3.s3Url" .) .Values.maintenance.server | quote }}
- name: BS3_BUCKET
  value: {{ .Values.csi.bucket | quote }}
- name: BS3_PREFIX
  value: {{ .Values.csi.prefix | quote }}
- name: BS3_ACCESS_KEY
  valueFrom:
    secretKeyRef:
      name: {{ include "bs3.secretName" . }}
      key: user
- name: BS3_SECRET_KEY
  valueFrom:
    secretKeyRef:
      name: {{ include "bs3.secretName" . }}
      key: password
- name: BS3_REGION
  value: {{ .Values.csi.region | quote }}
{{- end -}}
{{- end -}}

{{/* Sanitize a volume name for use in a Kubernetes resource name. */}}
{{- define "bs3.sanitizeName" -}}
{{- . | toString | lower | replace "." "-" | replace "_" "-" | replace "/" "-" | trunc 45 | trimAll "-." | trimSuffix "-" -}}
{{- end -}}
