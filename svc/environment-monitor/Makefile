.PHONY: generate test run image helm-lint

IMAGE ?= environment-monitor:dev

generate:
	go run github.com/oapi-codegen/oapi-codegen/v2/cmd/oapi-codegen@v2.8.0 --config oapi-codegen.yaml openapi.yaml

test:
	go test ./...

run:
	go run ./cmd/server

image:
	docker build -t $(IMAGE) .

helm-lint:
	helm lint ../../deploy/helm/environment-monitor
